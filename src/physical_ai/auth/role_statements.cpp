#include "role_statements.hpp"

#include <cctype>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "access_control.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "lance_common.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "parser_extension_plan.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/session_identity.hpp"
#include "positional_arguments.hpp"

namespace duckdb {

namespace {

using hyleon::metadata::MetadataError;
using hyleon::metadata::MetadataStore;
using hyleon::metadata::PrivilegeInfo;
using hyleon::metadata::RoleInfo;
using hyleon::metadata::RoleMemberInfo;
using hyleon::metadata::RoleUpdate;
using hyleon::metadata::WriteResult;

[[noreturn]] void ThrowRoleNotFound(const std::string& name) {
  throw std::runtime_error("role \"" + name + "\" does not exist");
}

[[noreturn]] void ThrowRoleAlreadyExists(const std::string& name) {
  throw std::runtime_error("role \"" + name + "\" already exists");
}

std::string ObjectTypeName(HyleonRoleObjectKind kind) {
  if (kind == HyleonRoleObjectKind::Catalog) {
    return "catalog";
  }
  if (kind == HyleonRoleObjectKind::Schema) {
    return "schema";
  }
  return "table";
}

std::string JoinPrivileges(const std::vector<std::string>& privileges) {
  std::string joined;
  for (const auto& privilege : privileges) {
    if (!joined.empty()) {
      joined += ",";
    }
    joined += privilege;
  }
  return joined;
}

std::vector<std::string> SplitPrivileges(const std::string& text) {
  std::vector<std::string> privileges;
  size_t start = 0;
  while (start < text.size()) {
    const auto comma = text.find(',', start);
    const auto end = comma == std::string::npos ? text.size() : comma;
    if (end > start) {
      privileges.push_back(text.substr(start, end - start));
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return privileges;
}

std::string UpperAsciiText(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (const char character : text) {
    result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(character))));
  }
  return result;
}

std::string ResolveRoleSpec(ClientContext& context, std::string_view requested) {
  const auto upper = UpperAsciiText(requested);
  if (upper == "CURRENT_USER" || upper == "SESSION_USER") {
    const auto* identity = hyleon::auth::FindSessionIdentity(context);
    if (identity != nullptr && identity->authenticated && !identity->role_name.empty()) {
      return identity->role_name;
    }
  }
  return std::string(requested);
}

int64_t GrantorId(ClientContext& context, MetadataStore& store) {
  const auto current = hyleon::auth::CurrentRoleId(context);
  if (current.has_value()) {
    return *current;
  }
  for (const auto& role : store.ListRoles()) {
    if (role.superuser) {
      return role.id;
    }
  }
  throw PermissionException("no superuser role exists to record as the grantor");
}

std::string ActorName(ClientContext& context) {
  const auto* identity = hyleon::auth::FindSessionIdentity(context);
  if (identity != nullptr && identity->authenticated && !identity->role_name.empty()) {
    return identity->role_name;
  }
  return "internal";
}

int64_t ActorIdOrZero(ClientContext& context, MetadataStore& store) {
  const auto current = hyleon::auth::CurrentRoleId(context);
  if (current.has_value()) {
    return *current;
  }
  for (const auto& role : store.ListRoles()) {
    if (role.superuser) {
      return role.id;
    }
  }
  return 0;
}

struct ResolvedObject {
  std::string object_type;
  int64_t id = 0;
};

ResolvedObject ResolveObject(ClientContext& context, MetadataStore& store,
                             const std::string& object_type, const std::string& catalog,
                             const std::string& schema, const std::string& table) {
  if (object_type == "catalog") {
    hyleon::metadata::CatalogInfo info;
    if (!store.GetCatalog(catalog, info)) {
      throw CatalogException("Catalog with name %s does not exist", catalog.c_str());
    }
    return {object_type, info.id};
  }
  if (object_type == "schema") {
    const auto catalog_name = catalog.empty() ? LanceDefaultCatalogName(context) : catalog;
    hyleon::metadata::CatalogInfo catalog_info;
    if (!store.GetCatalog(catalog_name, catalog_info)) {
      throw CatalogException("Catalog with name %s does not exist", catalog_name.c_str());
    }
    hyleon::metadata::SchemaInfo schema_info;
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
  hyleon::metadata::CatalogInfo catalog_info;
  if (!store.GetCatalog(catalog_name, catalog_info)) {
    throw CatalogException("Catalog with name %s does not exist", catalog_name.c_str());
  }
  hyleon::metadata::SchemaInfo schema_info;
  if (!store.GetSchema(catalog_info.id, schema_name, schema_info)) {
    throw CatalogException("Schema with name %s does not exist", schema_name.c_str());
  }
  hyleon::metadata::TableInfo table_info;
  if (!store.GetTable(schema_info.id, table_name, table_info)) {
    throw CatalogException("Table with name %s does not exist", table_name.c_str());
  }
  return {object_type, table_info.id};
}

struct RoleStatementState final : public GlobalTableFunctionState {
  bool finished = false;
};

unique_ptr<GlobalTableFunctionState> RoleStatementInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  BeginRoleMetadataSession(context);
  return make_uniq<RoleStatementState>();
}

template <class BIND_DATA>
const BIND_DATA* BeginRoleStatement(TableFunctionInput& data, DataChunk& output) {
  auto& state = data.global_state->Cast<RoleStatementState>();
  if (state.finished) {
    output.SetChildCardinality(0);
    return nullptr;
  }
  state.finished = true;
  return &data.bind_data->Cast<BIND_DATA>();
}

template <class BIND_DATA>
unique_ptr<FunctionData> FinishRoleBind(unique_ptr<BIND_DATA> bind_data,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  return_types = {LogicalType::BOOLEAN};
  names = {Identifier("ok")};
  return std::move(bind_data);
}

struct CreateRoleBindData final : public TableFunctionData {
  std::string name;
  bool superuser = false;
  bool can_login = false;
  bool password_set = false;
  std::string password;
};

unique_ptr<FunctionData> CreateRoleBind([[maybe_unused]] ClientContext& context,
                                        [[maybe_unused]] TableFunctionBindInput& input,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  auto bind_data = make_uniq<CreateRoleBindData>();
  bind_data->name = physical_ai::ArgumentString(input, 0, "CreateRoleBind");
  bind_data->superuser = physical_ai::ArgumentBool(input, 1, "CreateRoleBind");
  bind_data->can_login = physical_ai::ArgumentBool(input, 2, "CreateRoleBind");
  bind_data->password_set = physical_ai::ArgumentBool(input, 3, "CreateRoleBind");
  bind_data->password = physical_ai::ArgumentString(input, 4, "CreateRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void CreateRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<CreateRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "create roles");
  auto& store = hyleon::auth::RequireMetadataStore(context);
  RoleInfo role;
  role.name = bind_data->name;
  role.superuser = bind_data->superuser;
  role.can_login = bind_data->can_login;
  if (bind_data->password_set && !bind_data->password.empty()) {
    role.password_verifier = hyleon::pgwire::GenerateScramVerifier(bind_data->password);
  }
  const auto written = store.CreateRole(role);
  if (written == WriteResult::Duplicate) {
    ThrowRoleAlreadyExists(bind_data->name);
  }
  if (written != WriteResult::Changed) {
    throw std::runtime_error("could not create role \"" + bind_data->name + "\"");
  }
  hyleon::pgwire::LogRoleEvent("role_create", ActorName(context), bind_data->name);
  output.SetChildCardinality(0);
}

struct AlterRoleBindData final : public TableFunctionData {
  std::string name;
  bool has_can_login = false;
  bool can_login = false;
  bool has_superuser = false;
  bool superuser = false;
  bool password_set = false;
  bool password_null = false;
  std::string password;
};

unique_ptr<FunctionData> AlterRoleBind([[maybe_unused]] ClientContext& context,
                                       [[maybe_unused]] TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  auto bind_data = make_uniq<AlterRoleBindData>();
  bind_data->name = physical_ai::ArgumentString(input, 0, "AlterRoleBind");
  bind_data->has_can_login = physical_ai::ArgumentBool(input, 1, "AlterRoleBind");
  bind_data->can_login = physical_ai::ArgumentBool(input, 2, "AlterRoleBind");
  bind_data->has_superuser = physical_ai::ArgumentBool(input, 3, "AlterRoleBind");
  bind_data->superuser = physical_ai::ArgumentBool(input, 4, "AlterRoleBind");
  bind_data->password_set = physical_ai::ArgumentBool(input, 5, "AlterRoleBind");
  bind_data->password_null = physical_ai::ArgumentBool(input, 6, "AlterRoleBind");
  bind_data->password = physical_ai::ArgumentString(input, 7, "AlterRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void AlterRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<AlterRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = hyleon::auth::RequireMetadataStore(context);
  const auto target = ResolveRoleSpec(context, bind_data->name);
  if (!hyleon::auth::IsSuperuser(context)) {
    const auto current = hyleon::auth::CurrentRole(context);
    if (!current || current->name != target) {
      hyleon::auth::RequireSuperuser(context, "alter roles");
    }
    if (bind_data->has_can_login || bind_data->has_superuser || bind_data->password_null ||
        !bind_data->password_set || bind_data->password.empty()) {
      hyleon::pgwire::LogAuthorizationDenied(current->name, "operation", current->id, "SUPERUSER",
                                             "ALTER ROLE");
      throw PermissionException(
          "permission denied: only the current role's password can be changed");
    }
  }
  RoleUpdate update;
  if (bind_data->has_can_login) {
    update.can_login = bind_data->can_login;
  }
  if (bind_data->has_superuser) {
    update.superuser = bind_data->superuser;
  }
  if (bind_data->password_null) {
    update.clear_password = true;
  } else if (bind_data->password_set) {
    if (bind_data->password.empty()) {
      update.clear_password = true;
    } else {
      update.password_verifier = hyleon::pgwire::GenerateScramVerifier(bind_data->password);
    }
  }
  RoleInfo altered;
  const auto written = store.AlterRole(target, update, altered);
  if (written == WriteResult::NotFound) {
    ThrowRoleNotFound(target);
  }
  hyleon::pgwire::LogRoleEvent("role_alter", ActorName(context), target);
  output.SetChildCardinality(0);
}

struct RenameRoleBindData final : public TableFunctionData {
  std::string name;
  std::string new_name;
};

unique_ptr<FunctionData> RenameRoleBind([[maybe_unused]] ClientContext& context,
                                        [[maybe_unused]] TableFunctionBindInput& input,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  auto bind_data = make_uniq<RenameRoleBindData>();
  bind_data->name = physical_ai::ArgumentString(input, 0, "RenameRoleBind");
  bind_data->new_name = physical_ai::ArgumentString(input, 1, "RenameRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void RenameRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RenameRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "rename roles");
  auto& store = hyleon::auth::RequireMetadataStore(context);
  RoleInfo renamed;
  const auto written = store.RenameRole(bind_data->name, bind_data->new_name, renamed);
  if (written == WriteResult::NotFound) {
    ThrowRoleNotFound(bind_data->name);
  }
  if (written == WriteResult::Duplicate) {
    ThrowRoleAlreadyExists(bind_data->new_name);
  }
  hyleon::pgwire::LogRoleEvent("role_rename", ActorName(context), bind_data->new_name);
  output.SetChildCardinality(0);
}

struct RoleListBindData final : public TableFunctionData {
  std::vector<std::string> roles;
  std::string target;
};

unique_ptr<FunctionData> ReassignOwnedBind([[maybe_unused]] ClientContext& context,
                                           [[maybe_unused]] TableFunctionBindInput& input,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  auto bind_data = make_uniq<RoleListBindData>();
  bind_data->roles = SplitPrivileges(physical_ai::ArgumentString(input, 0, "ReassignOwnedBind"));
  bind_data->target = physical_ai::ArgumentString(input, 1, "ReassignOwnedBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void ReassignOwnedExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleListBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "reassign owned");
  auto& store = hyleon::auth::RequireMetadataStore(context);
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
  hyleon::pgwire::LogRoleEvent("reassign_owned", ActorName(context), target.name);
  output.SetChildCardinality(0);
}

unique_ptr<FunctionData> DropOwnedBind([[maybe_unused]] ClientContext& context,
                                       [[maybe_unused]] TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  auto bind_data = make_uniq<RoleListBindData>();
  bind_data->roles = SplitPrivileges(physical_ai::ArgumentString(input, 0, "DropOwnedBind"));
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
  hyleon::auth::RequireSuperuser(context, "drop owned");
  auto& store = hyleon::auth::RequireMetadataStore(context);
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
    hyleon::pgwire::LogRoleEvent("drop_owned", ActorName(context), role.name);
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

struct DropRoleBindData final : public TableFunctionData {
  std::string name;
};

unique_ptr<FunctionData> DropRoleBind([[maybe_unused]] ClientContext& context,
                                      [[maybe_unused]] TableFunctionBindInput& input,
                                      vector<LogicalType>& return_types,
                                      vector<Identifier>& names) {
  auto bind_data = make_uniq<DropRoleBindData>();
  bind_data->name = physical_ai::ArgumentString(input, 0, "DropRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void DropRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<DropRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "drop roles");
  auto& store = hyleon::auth::RequireMetadataStore(context);
  WriteResult written = WriteResult::NotFound;
  try {
    written = store.DropRole(bind_data->name);
  } catch (const MetadataError& error) {
    if (error.sqlstate() == "2BP01") {
      throw DependencyException("%s", error.what());
    }
    throw;
  }
  if (written == WriteResult::NotFound) {
    ThrowRoleNotFound(bind_data->name);
  }
  hyleon::pgwire::LogRoleEvent("role_drop", ActorName(context), bind_data->name);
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
  bind_data->role = physical_ai::ArgumentString(input, 0, "RoleMemberBind");
  bind_data->member = physical_ai::ArgumentString(input, 1, "RoleMemberBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void GrantRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleMemberBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "grant roles");
  auto& store = hyleon::auth::RequireMetadataStore(context);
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
  hyleon::pgwire::LogRoleMembershipEvent("role_grant", ActorName(context), bind_data->role,
                                         bind_data->member, grantor);
  output.SetChildCardinality(0);
}

void RevokeRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RoleMemberBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "revoke roles");
  auto& store = hyleon::auth::RequireMetadataStore(context);
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  RoleInfo member;
  if (!store.GetRole(bind_data->member, member)) {
    ThrowRoleNotFound(bind_data->member);
  }
  (void)store.RevokeRole(role.id, member.id);
  hyleon::pgwire::LogRoleMembershipEvent("role_revoke", ActorName(context), bind_data->role,
                                         bind_data->member, ActorIdOrZero(context, store));
  output.SetChildCardinality(0);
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
  bind_data->object_type = physical_ai::ArgumentString(input, 0, "PrivilegeBind");
  bind_data->catalog = physical_ai::ArgumentString(input, 1, "PrivilegeBind");
  bind_data->schema = physical_ai::ArgumentString(input, 2, "PrivilegeBind");
  bind_data->table = physical_ai::ArgumentString(input, 3, "PrivilegeBind");
  bind_data->role = physical_ai::ArgumentString(input, 4, "PrivilegeBind");
  bind_data->privileges = SplitPrivileges(physical_ai::ArgumentString(input, 5, "PrivilegeBind"));
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void GrantPrivilegeExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<PrivilegeBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = hyleon::auth::RequireMetadataStore(context);
  const auto object = ResolveObject(context, store, bind_data->object_type, bind_data->catalog,
                                    bind_data->schema, bind_data->table);
  hyleon::auth::RequireObjectOwner(context, object.object_type, object.id, "grant privileges");
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  const auto grantor = GrantorId(context, store);
  for (const auto& privilege : bind_data->privileges) {
    PrivilegeInfo info{object.object_type, object.id, role.id, privilege, grantor};
    try {
      (void)store.GrantPrivilege(info);
    } catch (const MetadataError& error) {
      if (error.sqlstate() == "2BP01") {
        throw DependencyException("%s", error.what());
      }
      throw;
    }
    hyleon::pgwire::LogPrivilegeEvent("privilege_grant", ActorName(context), bind_data->role,
                                      object.object_type, object.id, privilege, grantor);
  }
  output.SetChildCardinality(0);
}

void RevokePrivilegeExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<PrivilegeBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = hyleon::auth::RequireMetadataStore(context);
  const auto object = ResolveObject(context, store, bind_data->object_type, bind_data->catalog,
                                    bind_data->schema, bind_data->table);
  hyleon::auth::RequireObjectOwner(context, object.object_type, object.id, "revoke privileges");
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  const auto grantor = ActorIdOrZero(context, store);
  for (const auto& privilege : bind_data->privileges) {
    (void)store.RevokePrivilege(object.object_type, object.id, role.id, privilege);
    hyleon::pgwire::LogPrivilegeEvent("privilege_revoke", ActorName(context), bind_data->role,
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
  bind_data->object_type = physical_ai::ArgumentString(input, 0, "AlterOwnerBind");
  bind_data->catalog = physical_ai::ArgumentString(input, 1, "AlterOwnerBind");
  bind_data->schema = physical_ai::ArgumentString(input, 2, "AlterOwnerBind");
  bind_data->table = physical_ai::ArgumentString(input, 3, "AlterOwnerBind");
  bind_data->role = physical_ai::ArgumentString(input, 4, "AlterOwnerBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void AlterOwnerExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<AlterOwnerBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = hyleon::auth::RequireMetadataStore(context);
  const auto object = ResolveObject(context, store, bind_data->object_type, bind_data->catalog,
                                    bind_data->schema, bind_data->table);
  hyleon::auth::RequireObjectOwner(context, object.object_type, object.id, "change owner");
  RoleInfo role;
  if (!store.GetRole(bind_data->role, role)) {
    ThrowRoleNotFound(bind_data->role);
  }
  const auto written = store.SetOwner(object.object_type, object.id, role.id);
  if (written == WriteResult::NotFound) {
    throw CatalogException("object does not exist");
  }
  hyleon::pgwire::LogOwnerTransfer(ActorName(context), object.object_type, object.id,
                                   bind_data->role);
  output.SetChildCardinality(0);
}

TableFunction HyleonCreateRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::BOOLEAN,
                                         LogicalType::BOOLEAN, LogicalType::BOOLEAN,
                                         LogicalType::VARCHAR};
  return TableFunction("__hyleon_create_role", arguments, CreateRoleExec, CreateRoleBind,
                       RoleStatementInit);
}

TableFunction HyleonAlterRoleTableFunction() {
  vector<LogicalType> const arguments = {
      LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
      LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR};
  return TableFunction("__hyleon_alter_role", arguments, AlterRoleExec, AlterRoleBind,
                       RoleStatementInit);
}

TableFunction HyleonDropRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR};
  return TableFunction("__hyleon_drop_role", arguments, DropRoleExec, DropRoleBind,
                       RoleStatementInit);
}

TableFunction HyleonGrantRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return TableFunction("__hyleon_grant_role", arguments, GrantRoleExec, RoleMemberBind,
                       RoleStatementInit);
}

TableFunction HyleonRevokeRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return TableFunction("__hyleon_revoke_role", arguments, RevokeRoleExec, RoleMemberBind,
                       RoleStatementInit);
}

TableFunction HyleonGrantPrivilegeTableFunction() {
  vector<LogicalType> const arguments(6, LogicalType::VARCHAR);
  return TableFunction("__hyleon_grant_privilege", arguments, GrantPrivilegeExec, PrivilegeBind,
                       RoleStatementInit);
}

TableFunction HyleonRevokePrivilegeTableFunction() {
  vector<LogicalType> const arguments(6, LogicalType::VARCHAR);
  return TableFunction("__hyleon_revoke_privilege", arguments, RevokePrivilegeExec, PrivilegeBind,
                       RoleStatementInit);
}

TableFunction HyleonAlterOwnerTableFunction() {
  vector<LogicalType> const arguments(5, LogicalType::VARCHAR);
  return TableFunction("__hyleon_alter_owner", arguments, AlterOwnerExec, AlterOwnerBind,
                       RoleStatementInit);
}

TableFunction HyleonRenameRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return TableFunction("__hyleon_rename_role", arguments, RenameRoleExec, RenameRoleBind,
                       RoleStatementInit);
}

TableFunction HyleonReassignOwnedTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return TableFunction("__hyleon_reassign_owned", arguments, ReassignOwnedExec, ReassignOwnedBind,
                       RoleStatementInit);
}

TableFunction HyleonDropOwnedTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR};
  return TableFunction("__hyleon_drop_owned", arguments, DropOwnedExec, DropOwnedBind,
                       RoleStatementInit);
}

ParserExtensionPlanResult HyleonRolePlan([[maybe_unused]] ParserExtensionInfo* info,
                                         [[maybe_unused]] ClientContext& context,
                                         unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* data = dynamic_cast<HyleonRoleParseData*>(parse_data_p.get());
  if (data == nullptr) {
    throw InternalException("HyleonRolePlan received unexpected parse data");
  }
  ParserExtensionPlanResult result;
  switch (data->kind) {
    case HyleonRoleParseData::Kind::CreateRole:
      result.function = HyleonCreateRoleTableFunction();
      result.parameters = {Value(data->role), Value::BOOLEAN(data->superuser.value_or(false)),
                           Value::BOOLEAN(data->can_login.value_or(false)),
                           Value::BOOLEAN(data->password_set), Value(data->password)};
      break;
    case HyleonRoleParseData::Kind::AlterRole:
      result.function = HyleonAlterRoleTableFunction();
      result.parameters = {Value(data->role),
                           Value::BOOLEAN(data->can_login.has_value()),
                           Value::BOOLEAN(data->can_login.value_or(false)),
                           Value::BOOLEAN(data->superuser.has_value()),
                           Value::BOOLEAN(data->superuser.value_or(false)),
                           Value::BOOLEAN(data->password_set),
                           Value::BOOLEAN(data->password_null),
                           Value(data->password)};
      break;
    case HyleonRoleParseData::Kind::RenameRole:
      result.function = HyleonRenameRoleTableFunction();
      result.parameters = {Value(data->role), Value(data->new_name)};
      break;
    case HyleonRoleParseData::Kind::ReassignOwned:
      result.function = HyleonReassignOwnedTableFunction();
      result.parameters = {Value(JoinPrivileges(data->roles)), Value(data->role)};
      break;
    case HyleonRoleParseData::Kind::DropOwned:
      result.function = HyleonDropOwnedTableFunction();
      result.parameters = {Value(JoinPrivileges(data->roles))};
      break;
    case HyleonRoleParseData::Kind::DropRole:
      result.function = HyleonDropRoleTableFunction();
      result.parameters = {Value(data->role)};
      break;
    case HyleonRoleParseData::Kind::GrantRole:
    case HyleonRoleParseData::Kind::RevokeRole:
      result.function = data->kind == HyleonRoleParseData::Kind::GrantRole
                            ? HyleonGrantRoleTableFunction()
                            : HyleonRevokeRoleTableFunction();
      result.parameters = {Value(data->role), Value(data->member)};
      break;
    case HyleonRoleParseData::Kind::GrantPrivilege:
    case HyleonRoleParseData::Kind::RevokePrivilege:
      result.function = data->kind == HyleonRoleParseData::Kind::GrantPrivilege
                            ? HyleonGrantPrivilegeTableFunction()
                            : HyleonRevokePrivilegeTableFunction();
      result.parameters = {Value(ObjectTypeName(data->object_kind)),
                           Value(data->catalog),
                           Value(data->schema),
                           Value(data->table),
                           Value(data->role),
                           Value(JoinPrivileges(data->privileges))};
      break;
    case HyleonRoleParseData::Kind::AlterOwner:
      result.function = HyleonAlterOwnerTableFunction();
      result.parameters = {Value(ObjectTypeName(data->object_kind)), Value(data->catalog),
                           Value(data->schema), Value(data->table), Value(data->role)};
      break;
    default:
      throw InternalException("unknown hyleon role statement kind");
  }
  result.return_type = StatementReturnType::NOTHING;
  return result;
}

std::string ObjectDescription(const HyleonRoleParseData& data) {
  const auto type = ObjectTypeName(data.object_kind);
  if (data.object_kind == HyleonRoleObjectKind::Catalog) {
    return type + " " + data.catalog;
  }
  if (data.object_kind == HyleonRoleObjectKind::Schema) {
    return type + " " + (data.catalog.empty() ? std::string() : data.catalog + ".") + data.schema;
  }
  std::string name;
  if (!data.catalog.empty()) {
    name += data.catalog + ".";
  }
  if (!data.schema.empty()) {
    name += data.schema + ".";
  }
  name += data.table;
  return type + " " + name;
}

}

unique_ptr<ParserExtensionParseData> HyleonRoleParseData::Copy() const {
  auto copy = make_uniq<HyleonRoleParseData>();
  copy->kind = kind;
  copy->object_kind = object_kind;
  copy->role = role;
  copy->member = member;
  copy->catalog = catalog;
  copy->schema = schema;
  copy->table = table;
  copy->privileges = privileges;
  copy->can_login = can_login;
  copy->superuser = superuser;
  copy->password_set = password_set;
  copy->password_null = password_null;
  copy->password = password;
  copy->new_name = new_name;
  copy->roles = roles;
  return copy;
}

std::string HyleonRoleParseData::ToString() const {
  switch (kind) {
    case Kind::CreateRole:
      return "CREATE ROLE " + role;
    case Kind::AlterRole:
      return "ALTER ROLE " + role;
    case Kind::DropRole:
      return "DROP ROLE " + role;
    case Kind::GrantRole:
      return "GRANT " + role + " TO " + member;
    case Kind::RevokeRole:
      return "REVOKE " + role + " FROM " + member;
    case Kind::GrantPrivilege:
      return "GRANT " + JoinPrivileges(privileges) + " ON " + ObjectDescription(*this) + " TO " +
             role;
    case Kind::RevokePrivilege:
      return "REVOKE " + JoinPrivileges(privileges) + " ON " + ObjectDescription(*this) + " FROM " +
             role;
    case Kind::AlterOwner:
      return "ALTER " + ObjectDescription(*this) + " OWNER TO " + role;
    case Kind::RenameRole:
      return "ALTER ROLE " + role + " RENAME TO " + new_name;
    case Kind::ReassignOwned:
      return "REASSIGN OWNED BY " + JoinPrivileges(roles) + " TO " + role;
    case Kind::DropOwned:
      return "DROP OWNED BY " + JoinPrivileges(roles);
    default:
      return "HYLEON ROLE";
  }
}

ParserExtension HyleonRoleParserExtension() {
  return physical_ai::StatementParserExtension(HyleonRolePlan);
}

void InitializeHyleonRolePlan() {
  physical_ai::InstallStatementParserExtension(
      physical_ai::StatementParserExtension(HyleonRolePlan), HyleonRolePlan);
}

void RegisterHyleonRoleStatements(ExtensionLoader& loader) {
  InitializeHyleonRolePlan();
  loader.RegisterFunction(HyleonCreateRoleTableFunction());
  loader.RegisterFunction(HyleonAlterRoleTableFunction());
  loader.RegisterFunction(HyleonDropRoleTableFunction());
  loader.RegisterFunction(HyleonGrantRoleTableFunction());
  loader.RegisterFunction(HyleonRevokeRoleTableFunction());
  loader.RegisterFunction(HyleonGrantPrivilegeTableFunction());
  loader.RegisterFunction(HyleonRevokePrivilegeTableFunction());
  loader.RegisterFunction(HyleonAlterOwnerTableFunction());
  loader.RegisterFunction(HyleonRenameRoleTableFunction());
  loader.RegisterFunction(HyleonReassignOwnedTableFunction());
  loader.RegisterFunction(HyleonDropOwnedTableFunction());
}

}
