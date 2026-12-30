#include "duckdb/hyleon/auth/auth_functions.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"

#include "duckdb/hyleon/auth/access_control.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/hyleon/extension/value_row_emitter.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/security_observability.hpp"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>
#include <vector>
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::detail;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace duckdb::hyleon::auth {

namespace {

using duckdb::CatalogException;
using duckdb::ClientContext;
using duckdb::DataChunk;
using duckdb::FunctionData;
using duckdb::GlobalTableFunctionState;
using duckdb::Identifier;
using duckdb::idx_t;
using duckdb::LogicalType;
using duckdb::make_uniq;
using duckdb::PermissionException;
using duckdb::TableFunction;
using duckdb::TableFunctionBindInput;
using duckdb::TableFunctionData;
using duckdb::TableFunctionInitInput;
using duckdb::TableFunctionInput;
using duckdb::unique_ptr;
using duckdb::Value;
using duckdb::vector;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::PrivilegeInfo;
using ::hyleon::metadata::RoleInfo;
using ::hyleon::metadata::WriteResult;

struct AuthRowsGlobalState final : public GlobalTableFunctionState {
  vector<vector<Value>> rows;
  idx_t offset = 0;
};

void RequireAuthFunctionAccess(ClientContext& context, const char* name) {
  if (IsInternalSession(context)) {
    return;
  }
  RequireSuperuser(context, name);
}

MetadataStore& RequireFunctionMetadataStore(ClientContext& context, const char* name) {
  if (!duckdb::hyleon::storage::lance::sql::MetadataStoreConfigured(context)) {
    throw CatalogException("%s requires the metadata store to be configured", name);
  }
  return duckdb::hyleon::storage::lance::sql::GetAuthMetadataStore(context);
}

void EmitAuthRows(ClientContext& context, TableFunctionInput& data, DataChunk& output,
                  const char* name) {
  (void)context;
  auto& state = data.global_state->Cast<AuthRowsGlobalState>();
  duckdb::hyleon::extension::EmitValueRows(output, state.rows, state.offset, name);
}

unique_ptr<FunctionData> RoleListBind(ClientContext& context, TableFunctionBindInput& input,
                                      vector<LogicalType>& return_types,
                                      vector<Identifier>& names) {
  (void)input;
  RequireAuthFunctionAccess(context, "__hyleon_role_list");
  if (!duckdb::hyleon::storage::lance::sql::MetadataStoreConfigured(context)) {
    throw CatalogException("__hyleon_role_list requires the metadata store to be configured");
  }
  return_types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::BOOLEAN,
                  LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR,
                  LogicalType::VARCHAR};
  names = {Identifier("id"),
           Identifier("name"),
           Identifier("superuser"),
           Identifier("can_login"),
           Identifier("password_verifier"),
           Identifier("created_at"),
           Identifier("updated_at")};
  return nullptr;
}

unique_ptr<GlobalTableFunctionState> RoleListInit(ClientContext& context,
                                                  TableFunctionInitInput& input) {
  (void)input;
  RequireAuthFunctionAccess(context, "__hyleon_role_list");
  auto& store = RequireFunctionMetadataStore(context, "__hyleon_role_list");
  auto state = make_uniq<AuthRowsGlobalState>();
  for (const auto& role : store.ListRoles()) {
    state->rows.push_back(
        vector<Value>{Value::BIGINT(role.id), Value(role.name), Value::BOOLEAN(role.superuser),
                      Value::BOOLEAN(role.can_login), Value(role.password_verifier),
                      Value(role.created_at), Value(role.updated_at)});
  }
  return state;
}

void RoleListFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  EmitAuthRows(context, data, output, "__hyleon_role_list");
}

unique_ptr<FunctionData> RoleMemberListBind(ClientContext& context, TableFunctionBindInput& input,
                                            vector<LogicalType>& return_types,
                                            vector<Identifier>& names) {
  (void)input;
  RequireAuthFunctionAccess(context, "__hyleon_role_member_list");
  if (!duckdb::hyleon::storage::lance::sql::MetadataStoreConfigured(context)) {
    throw CatalogException(
        "__hyleon_role_member_list requires the metadata "
        "store to be configured");
  }
  return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
                  LogicalType::BIGINT};
  names = {Identifier("id"), Identifier("role_id"), Identifier("member_id"),
           Identifier("grantor_id")};
  return nullptr;
}

unique_ptr<GlobalTableFunctionState> RoleMemberListInit(ClientContext& context,
                                                        TableFunctionInitInput& input) {
  (void)input;
  RequireAuthFunctionAccess(context, "__hyleon_role_member_list");
  auto& store = RequireFunctionMetadataStore(context, "__hyleon_role_member_list");
  auto state = make_uniq<AuthRowsGlobalState>();
  for (const auto& member : store.ListRoleMembers()) {
    state->rows.push_back(vector<Value>{Value::BIGINT(member.id), Value::BIGINT(member.role_id),
                                        Value::BIGINT(member.member_id),
                                        Value::BIGINT(member.grantor_id)});
  }
  return state;
}

void RoleMemberListFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  EmitAuthRows(context, data, output, "__hyleon_role_member_list");
}

unique_ptr<FunctionData> PrivilegeListBind(ClientContext& context, TableFunctionBindInput& input,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  (void)input;
  RequireAuthFunctionAccess(context, "__hyleon_privilege_list");
  if (!duckdb::hyleon::storage::lance::sql::MetadataStoreConfigured(context)) {
    throw CatalogException("__hyleon_privilege_list requires the metadata store to be configured");
  }
  return_types = {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT,
                  LogicalType::VARCHAR, LogicalType::BIGINT};
  names = {Identifier("object_type"), Identifier("object_id"), Identifier("role_id"),
           Identifier("privilege"), Identifier("grantor_id")};
  return nullptr;
}

unique_ptr<GlobalTableFunctionState> PrivilegeListInit(ClientContext& context,
                                                       TableFunctionInitInput& input) {
  (void)input;
  RequireAuthFunctionAccess(context, "__hyleon_privilege_list");
  auto& store = RequireFunctionMetadataStore(context, "__hyleon_privilege_list");
  vector<PrivilegeInfo> privileges;
  for (const auto& role : store.ListRoles()) {
    auto role_privileges = store.ListPrivilegesForRole(role.id);
    privileges.insert(privileges.end(), role_privileges.begin(), role_privileges.end());
  }
  std::sort(privileges.begin(), privileges.end(),
            [](const PrivilegeInfo& left, const PrivilegeInfo& right) {
              if (left.object_type != right.object_type) {
                return left.object_type < right.object_type;
              }
              if (left.object_id != right.object_id) {
                return left.object_id < right.object_id;
              }
              if (left.role_id != right.role_id) {
                return left.role_id < right.role_id;
              }
              if (left.privilege != right.privilege) {
                return left.privilege < right.privilege;
              }
              return left.grantor_id < right.grantor_id;
            });
  auto state = make_uniq<AuthRowsGlobalState>();
  for (const auto& privilege : privileges) {
    state->rows.push_back(
        vector<Value>{Value(privilege.object_type), Value::BIGINT(privilege.object_id),
                      Value::BIGINT(privilege.role_id), Value(privilege.privilege),
                      Value::BIGINT(privilege.grantor_id)});
  }
  return state;
}

void PrivilegeListFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  EmitAuthRows(context, data, output, "__hyleon_privilege_list");
}

struct BootstrapRoleBindData final : public TableFunctionData {
  std::string role;
  std::string verifier;
};

std::string RequiredTextArgument(const vector<Value>& inputs, idx_t index, const char* function) {
  if (inputs.size() <= index || inputs[index].IsNull()) {
    throw duckdb::BinderException("%s requires non-null role and verifier inputs", function);
  }
  try {
    return inputs[index].GetValue<std::string>();
  } catch (const std::exception&) {
    throw duckdb::BinderException("%s requires VARCHAR role and verifier inputs", function);
  }
}

unique_ptr<FunctionData> BootstrapRoleBind(ClientContext& context, TableFunctionBindInput& input,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  RequireAuthFunctionAccess(context, "__hyleon_bootstrap_role");
  if (input.inputs.size() != 2) {
    throw duckdb::BinderException("__hyleon_bootstrap_role takes (role, verifier)");
  }
  auto bind_data = make_uniq<BootstrapRoleBindData>();
  bind_data->role = RequiredTextArgument(input.inputs, 0, "__hyleon_bootstrap_role");
  bind_data->verifier = RequiredTextArgument(input.inputs, 1, "__hyleon_bootstrap_role");
  if (bind_data->role.empty()) {
    throw duckdb::BinderException("__hyleon_bootstrap_role requires a non-empty role name");
  }
  if (bind_data->verifier.empty()) {
    throw duckdb::BinderException("__hyleon_bootstrap_role requires a non-empty verifier");
  }
  if (!duckdb::hyleon::storage::lance::sql::MetadataStoreConfigured(context)) {
    throw CatalogException("__hyleon_bootstrap_role requires the metadata store to be configured");
  }
  return_types = {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::BOOLEAN,
                  LogicalType::BOOLEAN};
  names = {Identifier("id"), Identifier("name"), Identifier("superuser"), Identifier("can_login")};
  return bind_data;
}

unique_ptr<GlobalTableFunctionState> BootstrapRoleInit(ClientContext& context,
                                                       TableFunctionInitInput& input) {
  RequireAuthFunctionAccess(context, "__hyleon_bootstrap_role");
  auto& store = RequireFunctionMetadataStore(context, "__hyleon_bootstrap_role");
  const auto& bind_data = input.bind_data->Cast<BootstrapRoleBindData>();
  if (!store.ListRoles().empty()) {
    throw PermissionException(
        "permission denied: __hyleon_bootstrap_role "
        "requires an empty role table");
  }
  RoleInfo role;
  role.name = bind_data.role;
  role.superuser = true;
  role.can_login = true;
  role.password_verifier = bind_data.verifier;
  const auto result = store.CreateRole(role);
  if (result != WriteResult::Changed || role.id <= 0) {
    throw PermissionException(
        "permission denied: __hyleon_bootstrap_role "
        "could not create the bootstrap role");
  }
  store.ClaimUnownedObjects(role.id);
  ::hyleon::pgwire::LogRoleEvent("role_create", "bootstrap", role.name);
  auto state = make_uniq<AuthRowsGlobalState>();
  state->rows.push_back(vector<Value>{Value::BIGINT(role.id), Value(role.name),
                                      Value::BOOLEAN(role.superuser),
                                      Value::BOOLEAN(role.can_login)});
  return state;
}

void BootstrapRoleFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  EmitAuthRows(context, data, output, "__hyleon_bootstrap_role");
}

TableFunction MakeAuthTableFunction(const char* name, const vector<LogicalType>& arguments,
                                    duckdb::table_function_t function,
                                    duckdb::table_function_bind_t bind,
                                    duckdb::table_function_init_global_t init) {
  TableFunction table(name, arguments, function, bind, init);
  table.projection_pushdown = false;
  return table;
}

}
void RegisterAuthFunctions(duckdb::ExtensionLoader& loader) {
  auto& db = loader.GetDatabaseInstance();
  auto register_hidden = [&](const char* name, TableFunction function) {
    duckdb::CreateTableFunctionInfo info(std::move(function));
    ::hyleon::common::detail::RegisterHelperFunction(db, info, name);
  };
  register_hidden(
      "__hyleon_role_list",
      MakeAuthTableFunction("__hyleon_role_list", {}, RoleListFunc, RoleListBind, RoleListInit));
  register_hidden("__hyleon_role_member_list",
                  MakeAuthTableFunction("__hyleon_role_member_list", {}, RoleMemberListFunc,
                                        RoleMemberListBind, RoleMemberListInit));
  register_hidden("__hyleon_privilege_list",
                  MakeAuthTableFunction("__hyleon_privilege_list", {}, PrivilegeListFunc,
                                        PrivilegeListBind, PrivilegeListInit));
  register_hidden(
      "__hyleon_bootstrap_role",
      MakeAuthTableFunction("__hyleon_bootstrap_role", {LogicalType::VARCHAR, LogicalType::VARCHAR},
                            BootstrapRoleFunc, BootstrapRoleBind, BootstrapRoleInit));
}

void RegisterAuthPlannerExtension(duckdb::DatabaseInstance& db) {
  duckdb::PlannerExtension extension;
  extension.post_bind_function = &AuthorizeBoundStatement;
  duckdb::PlannerExtension::Register(db.config, std::move(extension));
}

}
