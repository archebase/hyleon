#include "duckdb/hyleon/auth/role_statements.hpp"

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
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

struct ResolvedObject {
  std::string object_type;
  int64_t id = 0;
};

ResolvedObject ResolveObject(ClientContext& context, MetadataStore& store,
                             const std::string& object_type, const std::string& catalog,
                             const std::string& schema, const std::string& table) {
  if (object_type == "catalog") {
    ::hyleon::metadata::CatalogInfo info;
    if (!store.GetCatalog(catalog, info)) {
      throw CatalogException("Catalog with name %s does not exist", catalog.c_str());
    }
    return {object_type, info.id};
  }
  if (object_type == "schema") {
    const auto catalog_name = catalog.empty() ? LanceDefaultCatalogName(context) : catalog;
    ::hyleon::metadata::CatalogInfo catalog_info;
    if (!store.GetCatalog(catalog_name, catalog_info)) {
      throw CatalogException("Catalog with name %s does not exist", catalog_name.c_str());
    }
    ::hyleon::metadata::SchemaInfo schema_info;
    if (!store.GetSchema(catalog_info.id, schema, schema_info)) {
      throw CatalogException("Schema with name %s does not exist", schema.c_str());
    }
    return {object_type, schema_info.id};
  }
  const auto raw = QualifiedName(Identifier(catalog), Identifier(schema), Identifier(table));
  const auto qualified = LanceQualifyTableName(context, raw);
  const auto catalog_name = qualified.Catalog().GetIdentifierName();
  const auto schema_name = qualified.Schema().GetIdentifierName();
  const auto table_name = qualified.Name().GetIdentifierName();
  ::hyleon::metadata::CatalogInfo catalog_info;
  if (!store.GetCatalog(catalog_name, catalog_info)) {
    throw CatalogException("Catalog with name %s does not exist", catalog_name.c_str());
  }
  ::hyleon::metadata::SchemaInfo schema_info;
  if (!store.GetSchema(catalog_info.id, schema_name, schema_info)) {
    throw CatalogException("Schema with name %s does not exist", schema_name.c_str());
  }
  ::hyleon::metadata::TableInfo table_info;
  if (!store.GetTable(schema_info.id, table_name, table_info)) {
    throw CatalogException("Table with name %s does not exist", table_name.c_str());
  }
  return {object_type, table_info.id};
}

struct PrivilegeBindData final : public TableFunctionData {
  std::string object_type;
  std::string catalog;
  std::string schema;
  std::string table;
  std::string role;
  std::vector<std::string> privileges;
};

unique_ptr<FunctionData> PrivilegeBind([[maybe_unused]] ClientContext& context,
                                       [[maybe_unused]] TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  auto bind_data = make_uniq<PrivilegeBindData>();
  bind_data->object_type = duckdb::hyleon::extension::ArgumentString(input, 0, "PrivilegeBind");
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 1, "PrivilegeBind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 2, "PrivilegeBind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 3, "PrivilegeBind");
  bind_data->role = duckdb::hyleon::extension::ArgumentString(input, 4, "PrivilegeBind");
  bind_data->privileges =
      SplitPrivileges(duckdb::hyleon::extension::ArgumentString(input, 5, "PrivilegeBind"));
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void GrantPrivilegeExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<PrivilegeBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  const auto object = ResolveObject(context, store, bind_data->object_type, bind_data->catalog,
                                    bind_data->schema, bind_data->table);
  duckdb::hyleon::auth::RequireObjectOwner(context, object.object_type, object.id,
                                           "grant privileges");
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  const auto grantor = GrantorId(context, store);
  for (const auto& privilege : bind_data->privileges) {
    const PrivilegeInfo info{object.object_type, object.id, role.id, privilege, grantor};
    try {
      (void)store.GrantPrivilege(info);
    } catch (const MetadataError& error) {
      if (error.sqlstate() == "2BP01") {
        throw DependencyException("%s", error.what());
      }
      throw;
    }
    ::hyleon::pgwire::LogPrivilegeEvent("privilege_grant", ActorName(context), bind_data->role,
                                        object.object_type, object.id, privilege, grantor);
  }
  output.SetChildCardinality(0);
}

void RevokePrivilegeExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<PrivilegeBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  const auto object = ResolveObject(context, store, bind_data->object_type, bind_data->catalog,
                                    bind_data->schema, bind_data->table);
  duckdb::hyleon::auth::RequireObjectOwner(context, object.object_type, object.id,
                                           "revoke privileges");
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  const auto grantor = ActorIdOrZero(context, store);
  for (const auto& privilege : bind_data->privileges) {
    (void)store.RevokePrivilege(object.object_type, object.id, role.id, privilege);
    ::hyleon::pgwire::LogPrivilegeEvent("privilege_revoke", ActorName(context), bind_data->role,
                                        object.object_type, object.id, privilege, grantor);
  }
  output.SetChildCardinality(0);
}

struct AlterOwnerBindData final : public TableFunctionData {
  std::string object_type;
  std::string catalog;
  std::string schema;
  std::string table;
  std::string role;
};

unique_ptr<FunctionData> AlterOwnerBind([[maybe_unused]] ClientContext& context,
                                        [[maybe_unused]] TableFunctionBindInput& input,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  auto bind_data = make_uniq<AlterOwnerBindData>();
  bind_data->object_type = duckdb::hyleon::extension::ArgumentString(input, 0, "AlterOwnerBind");
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 1, "AlterOwnerBind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 2, "AlterOwnerBind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 3, "AlterOwnerBind");
  bind_data->role = duckdb::hyleon::extension::ArgumentString(input, 4, "AlterOwnerBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void AlterOwnerExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<AlterOwnerBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  const auto object = ResolveObject(context, store, bind_data->object_type, bind_data->catalog,
                                    bind_data->schema, bind_data->table);
  duckdb::hyleon::auth::RequireObjectOwner(context, object.object_type, object.id, "change owner");
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  const auto written = store.SetOwner(object.object_type, object.id, role.id);
  if (written == WriteResult::NotFound) {
    throw CatalogException("object does not exist");
  }
  ::hyleon::pgwire::LogOwnerTransfer(ActorName(context), object.object_type, object.id,
                                     bind_data->role);
  output.SetChildCardinality(0);
}

}

using namespace detail;

TableFunction HyleonGrantPrivilegeTableFunction() {
  vector<LogicalType> const arguments(6, LogicalType::VARCHAR);
  return {"__hyleon_grant_privilege", arguments, GrantPrivilegeExec, PrivilegeBind,
          RoleStatementInit};
}

TableFunction HyleonRevokePrivilegeTableFunction() {
  vector<LogicalType> const arguments(6, LogicalType::VARCHAR);
  return {"__hyleon_revoke_privilege", arguments, RevokePrivilegeExec, PrivilegeBind,
          RoleStatementInit};
}

TableFunction HyleonAlterOwnerTableFunction() {
  vector<LogicalType> const arguments(5, LogicalType::VARCHAR);
  return {"__hyleon_alter_owner", arguments, AlterOwnerExec, AlterOwnerBind, RoleStatementInit};
}

}
