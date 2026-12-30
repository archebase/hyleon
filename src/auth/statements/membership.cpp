#include "duckdb/hyleon/auth/role_statements.hpp"

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/security_observability.hpp"

using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;
#include "../detail/role_statements_internal.hpp"

namespace duckdb::hyleon::auth {

namespace detail {

struct RoleListBindData final : public TableFunctionData {
  std::vector<std::string> roles;
  std::string target;
};

unique_ptr<FunctionData> ReassignOwnedBind([[maybe_unused]] ClientContext& context,
                                           [[maybe_unused]] TableFunctionBindInput& input,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  auto bind_data = make_uniq<RoleListBindData>();
  bind_data->roles =
      SplitPrivileges(duckdb::hyleon::extension::ArgumentString(input, 0, "ReassignOwnedBind"));
  bind_data->target = duckdb::hyleon::extension::ArgumentString(input, 1, "ReassignOwnedBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void ReassignOwnedExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleListBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "reassign owned");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  RoleInfo target;
  const auto target_name = ResolveRoleSpec(context, bind_data->target);
  if (!store.GetRole(target_name, target)) {
    ThrowRoleNotFound(target_name);
  }
  std::vector<int64_t> old_ids;
  old_ids.reserve(bind_data->roles.size());
  for (const auto& name : bind_data->roles) {
    const auto role_name = ResolveRoleSpec(context, name);
    RoleInfo role;
    if (!store.GetRole(role_name, role)) {
      ThrowRoleNotFound(role_name);
    }
    old_ids.push_back(role.id);
  }
  for (const auto old_id : old_ids) {
    (void)store.ReassignOwned(old_id, target.id);
  }
  ::hyleon::pgwire::LogRoleEvent("reassign_owned", ActorName(context), target.name);
  output.SetChildCardinality(0);
}

unique_ptr<FunctionData> DropOwnedBind([[maybe_unused]] ClientContext& context,
                                       [[maybe_unused]] TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  auto bind_data = make_uniq<RoleListBindData>();
  bind_data->roles =
      SplitPrivileges(duckdb::hyleon::extension::ArgumentString(input, 0, "DropOwnedBind"));
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

struct CatalogTreeSnapshot {
  struct TableRef {
    int64_t schema_id = 0;
    std::string name;
  };
  std::unordered_map<int64_t, std::string> catalog_names;
  std::unordered_map<int64_t, std::string> schema_names;
  std::unordered_map<int64_t, int64_t> schema_catalogs;
  std::unordered_map<int64_t, TableRef> tables;
  std::vector<std::string> catalog_order;
};

struct DroppedTableName {
  std::string catalog;
  std::string schema;
  std::string table;
};

struct DroppedSchemaName {
  std::string catalog;
  std::string schema;
};

CatalogTreeSnapshot TakeCatalogTreeSnapshot(MetadataStore& store) {
  CatalogTreeSnapshot snapshot;
  const auto tree = store.ListCatalogTrees(false, false);
  for (const auto& catalog : tree.catalogs) {
    snapshot.catalog_names.emplace(catalog.id, catalog.name);
    snapshot.catalog_order.push_back(catalog.name);
  }
  for (const auto& schema : tree.schemas) {
    snapshot.schema_names.emplace(schema.id, schema.name);
    snapshot.schema_catalogs.emplace(schema.id, schema.catalog_id);
  }
  for (const auto& table : tree.tables) {
    snapshot.tables.emplace(table.id, CatalogTreeSnapshot::TableRef{table.schema_id, table.name});
  }
  return snapshot;
}

void DropOwnedExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleListBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "drop owned");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  const auto before = TakeCatalogTreeSnapshot(store);
  std::vector<RoleInfo> targets;
  targets.reserve(bind_data->roles.size());
  for (const auto& name : bind_data->roles) {
    const auto role_name = ResolveRoleSpec(context, name);
    RoleInfo role;
    if (!store.GetRole(role_name, role)) {
      ThrowRoleNotFound(role_name);
    }
    targets.push_back(std::move(role));
  }
  std::unordered_set<int64_t> role_ids;
  for (const auto& role : targets) {
    role_ids.insert(role.id);
  }
  std::vector<OwnedLanceDataset> owned_datasets;
  for (const auto& catalog : store.ListAllCatalogs()) {
    auto schemas = store.ListSchemas(catalog.id);
    auto dropped_schemas = store.ListDroppedSchemas(catalog.id);
    schemas.insert(schemas.end(), dropped_schemas.begin(), dropped_schemas.end());
    for (const auto& schema : schemas) {
      const bool schema_owned = role_ids.find(schema.owner_id) != role_ids.end();
      auto tables = store.ListTables(schema.id);
      auto dropped_tables = store.ListDroppedTables(schema.id);
      tables.insert(tables.end(), dropped_tables.begin(), dropped_tables.end());
      for (const auto& table : tables) {
        if (schema_owned || role_ids.find(table.owner_id) != role_ids.end()) {
          owned_datasets.push_back({catalog, schema, table});
        }
      }
    }
  }
  if (!owned_datasets.empty()) {
    EnsureLanceOwnedDatasetsRemovable(context, store, owned_datasets);
  }
  for (const auto& role : targets) {
    (void)store.DropOwned(role.id);
    ::hyleon::pgwire::LogRoleEvent("drop_owned", ActorName(context), role.name);
  }
  const auto after = TakeCatalogTreeSnapshot(store);
  std::vector<DroppedTableName> dropped_tables;
  for (const auto& [table_id, table] : before.tables) {
    if (after.tables.find(table_id) != after.tables.end()) {
      continue;
    }
    const auto schema_it = before.schema_names.find(table.schema_id);
    const auto schema_catalog_it = before.schema_catalogs.find(table.schema_id);
    const auto catalog_it = before.catalog_names.find(
        schema_catalog_it != before.schema_catalogs.end() ? schema_catalog_it->second : 0);
    if (schema_it != before.schema_names.end() && catalog_it != before.catalog_names.end()) {
      dropped_tables.push_back({catalog_it->second, schema_it->second, table.name});
    }
  }
  std::vector<DroppedSchemaName> dropped_schemas;
  for (const auto& [schema_id, schema_name] : before.schema_names) {
    if (after.schema_names.find(schema_id) != after.schema_names.end()) {
      continue;
    }
    const auto catalog_id_it = before.schema_catalogs.find(schema_id);
    const auto catalog_it = before.catalog_names.find(
        catalog_id_it != before.schema_catalogs.end() ? catalog_id_it->second : 0);
    if (catalog_it != before.catalog_names.end()) {
      dropped_schemas.push_back({catalog_it->second, schema_name});
    }
  }
  if (context.transaction.IsAutoCommit()) {
    auto& manager = DatabaseManager::Get(context);
    for (const auto& catalog_name : before.catalog_order) {
      if (manager.GetDatabase(Identifier(catalog_name)) == nullptr) {
        continue;
      }
      LanceRefreshAutoCommitSnapshot(context,
                                     Catalog::GetCatalog(context, Identifier(catalog_name)), store);
    }
  }
  for (const auto& dropped : dropped_tables) {
    DropLanceMaterializedTableEntry(context, dropped.catalog, dropped.schema, dropped.table);
  }
  for (const auto& dropped : dropped_schemas) {
    DropLanceMaterializedSchemaEntry(context, dropped.catalog, dropped.schema);
  }
  if (!owned_datasets.empty() && context.transaction.IsAutoCommit()) {
    RemoveLanceOwnedDatasets(context, owned_datasets);
  } else if (!owned_datasets.empty()) {
    auto datasets = std::move(owned_datasets);
    AddRoleMetadataCommitAction(context,
                                [datasets = std::move(datasets)](ClientContext& cleanup_context) {
                                  RemoveLanceOwnedDatasets(cleanup_context, datasets);
                                });
  }
  output.SetChildCardinality(0);
}

struct RoleMemberBindData final : public TableFunctionData {
  std::string role;
  std::string member;
};

unique_ptr<FunctionData> RoleMemberBind([[maybe_unused]] ClientContext& context,
                                        [[maybe_unused]] TableFunctionBindInput& input,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  auto bind_data = make_uniq<RoleMemberBindData>();
  bind_data->role = duckdb::hyleon::extension::ArgumentString(input, 0, "RoleMemberBind");
  bind_data->member = duckdb::hyleon::extension::ArgumentString(input, 1, "RoleMemberBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void GrantRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleMemberBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "grant roles");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  RoleInfo member;
  if (!store.GetRole(bind_data->member, member)) {
    ThrowRoleNotFound(bind_data->member);
  }
  const auto grantor = GrantorId(context, store);
  RoleMemberInfo membership;
  WriteResult written = WriteResult::NotFound;
  try {
    written = store.GrantRole(role.id, member.id, grantor, membership);
    if (written == WriteResult::NotFound) {
      ThrowRoleNotFound(bind_data->role);
    }
  } catch (const MetadataError& error) {
    if (error.sqlstate() == "2BP01") {
      throw DependencyException("%s", error.what());
    }
    throw;
  }
  ::hyleon::pgwire::LogRoleMembershipEvent("role_grant", ActorName(context), bind_data->role,
                                           bind_data->member, grantor);
  output.SetChildCardinality(0);
}

void RevokeRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleMemberBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "revoke roles");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  RoleInfo member;
  if (!store.GetRole(bind_data->member, member)) {
    ThrowRoleNotFound(bind_data->member);
  }
  (void)store.RevokeRole(role.id, member.id);
  ::hyleon::pgwire::LogRoleMembershipEvent("role_revoke", ActorName(context), bind_data->role,
                                           bind_data->member, ActorIdOrZero(context, store));
  output.SetChildCardinality(0);
}

}

using namespace detail;

TableFunction HyleonGrantRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return {"__hyleon_grant_role", arguments, GrantRoleExec, RoleMemberBind, RoleStatementInit};
}

TableFunction HyleonRevokeRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return {"__hyleon_revoke_role", arguments, RevokeRoleExec, RoleMemberBind, RoleStatementInit};
}

TableFunction HyleonReassignOwnedTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return {"__hyleon_reassign_owned", arguments, ReassignOwnedExec, ReassignOwnedBind,
          RoleStatementInit};
}

TableFunction HyleonDropOwnedTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR};
  return {"__hyleon_drop_owned", arguments, DropOwnedExec, DropOwnedBind, RoleStatementInit};
}

}
