#include "duckdb/hyleon/auth/role_statements.hpp"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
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
#include "hyleon/pgwire/scram.hpp"
#include "hyleon/pgwire/security_observability.hpp"
#include "hyleon/pgwire/session_identity.hpp"
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;
#include "../detail/role_statements_internal.hpp"

namespace duckdb::hyleon::auth {

namespace detail {

using ::hyleon::metadata::MetadataError;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::RoleInfo;
using ::hyleon::metadata::RoleUpdate;
using ::hyleon::metadata::WriteResult;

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
    const auto* identity = ::hyleon::pgwire::FindSessionIdentity(context);
    if (identity != nullptr && identity->authenticated && !identity->role_name.empty()) {
      return identity->role_name;
    }
  }
  return std::string(requested);
}

int64_t GrantorId(ClientContext& context, MetadataStore& store) {
  const auto current = duckdb::hyleon::auth::CurrentRoleId(context);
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
  const auto* identity = ::hyleon::pgwire::FindSessionIdentity(context);
  if (identity != nullptr && identity->authenticated && !identity->role_name.empty()) {
    return identity->role_name;
  }
  return "internal";
}

int64_t ActorIdOrZero(ClientContext& context, MetadataStore& store) {
  const auto current = duckdb::hyleon::auth::CurrentRoleId(context);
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

unique_ptr<GlobalTableFunctionState> RoleStatementInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  BeginRoleMetadataSession(context);
  return make_uniq<RoleStatementState>();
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
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "CreateRoleBind");
  bind_data->superuser = duckdb::hyleon::extension::ArgumentBool(input, 1, "CreateRoleBind");
  bind_data->can_login = duckdb::hyleon::extension::ArgumentBool(input, 2, "CreateRoleBind");
  bind_data->password_set = duckdb::hyleon::extension::ArgumentBool(input, 3, "CreateRoleBind");
  bind_data->password = duckdb::hyleon::extension::ArgumentString(input, 4, "CreateRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void CreateRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<CreateRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "create roles");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  RoleInfo role;
  role.name = bind_data->name;
  role.superuser = bind_data->superuser;
  role.can_login = bind_data->can_login;
  if (bind_data->password_set && !bind_data->password.empty()) {
    role.password_verifier = ::hyleon::pgwire::GenerateScramVerifier(bind_data->password);
  }
  const auto written = store.CreateRole(role);
  if (written == WriteResult::Duplicate) {
    ThrowRoleAlreadyExists(bind_data->name);
  }
  if (written != WriteResult::Changed) {
    throw std::runtime_error("could not create role \"" + bind_data->name + "\"");
  }
  ::hyleon::pgwire::LogRoleEvent("role_create", ActorName(context), bind_data->name);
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
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "AlterRoleBind");
  bind_data->has_can_login = duckdb::hyleon::extension::ArgumentBool(input, 1, "AlterRoleBind");
  bind_data->can_login = duckdb::hyleon::extension::ArgumentBool(input, 2, "AlterRoleBind");
  bind_data->has_superuser = duckdb::hyleon::extension::ArgumentBool(input, 3, "AlterRoleBind");
  bind_data->superuser = duckdb::hyleon::extension::ArgumentBool(input, 4, "AlterRoleBind");
  bind_data->password_set = duckdb::hyleon::extension::ArgumentBool(input, 5, "AlterRoleBind");
  bind_data->password_null = duckdb::hyleon::extension::ArgumentBool(input, 6, "AlterRoleBind");
  bind_data->password = duckdb::hyleon::extension::ArgumentString(input, 7, "AlterRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void AlterRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<AlterRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  const auto target = ResolveRoleSpec(context, bind_data->name);
  if (!duckdb::hyleon::auth::IsSuperuser(context)) {
    const auto current = duckdb::hyleon::auth::CurrentRole(context);
    if (!current) {
      duckdb::hyleon::auth::RequireSuperuser(context, "alter roles");
      throw PermissionException("permission denied: current role is unavailable");
    }
    if (current->name != target) {
      duckdb::hyleon::auth::RequireSuperuser(context, "alter roles");
    }
    if (bind_data->has_can_login || bind_data->has_superuser || bind_data->password_null ||
        !bind_data->password_set || bind_data->password.empty()) {
      ::hyleon::pgwire::LogAuthorizationDenied(current->name, "operation", current->id, "SUPERUSER",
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
      update.password_verifier = ::hyleon::pgwire::GenerateScramVerifier(bind_data->password);
    }
  }
  RoleInfo altered;
  const auto written = store.AlterRole(target, update, altered);
  if (written == WriteResult::NotFound) {
    ThrowRoleNotFound(target);
  }
  ::hyleon::pgwire::LogRoleEvent("role_alter", ActorName(context), target);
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
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "RenameRoleBind");
  bind_data->new_name = duckdb::hyleon::extension::ArgumentString(input, 1, "RenameRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void RenameRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<RenameRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "rename roles");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
  RoleInfo renamed;
  const auto written = store.RenameRole(bind_data->name, bind_data->new_name, renamed);
  if (written == WriteResult::NotFound) {
    ThrowRoleNotFound(bind_data->name);
  }
  if (written == WriteResult::Duplicate) {
    ThrowRoleAlreadyExists(bind_data->new_name);
  }
  ::hyleon::pgwire::LogRoleEvent("role_rename", ActorName(context), bind_data->new_name);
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
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "DropRoleBind");
  return FinishRoleBind(std::move(bind_data), return_types, names);
}

void DropRoleExec(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginRoleStatement<DropRoleBindData>(data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "drop roles");
  auto& store = duckdb::hyleon::auth::RequireMetadataStore(context);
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
  ::hyleon::pgwire::LogRoleEvent("role_drop", ActorName(context), bind_data->name);
  output.SetChildCardinality(0);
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

using namespace detail;

TableFunction HyleonCreateRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::BOOLEAN,
                                         LogicalType::BOOLEAN, LogicalType::BOOLEAN,
                                         LogicalType::VARCHAR};
  return {"__hyleon_create_role", arguments, CreateRoleExec, CreateRoleBind, RoleStatementInit};
}

TableFunction HyleonAlterRoleTableFunction() {
  vector<LogicalType> const arguments = {
      LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
      LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR};
  return {"__hyleon_alter_role", arguments, AlterRoleExec, AlterRoleBind, RoleStatementInit};
}

TableFunction HyleonDropRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR};
  return {"__hyleon_drop_role", arguments, DropRoleExec, DropRoleBind, RoleStatementInit};
}

TableFunction HyleonRenameRoleTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::VARCHAR};
  return {"__hyleon_rename_role", arguments, RenameRoleExec, RenameRoleBind, RoleStatementInit};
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
  return duckdb::hyleon::extension::StatementParserExtension(HyleonRolePlan);
}

void InitializeHyleonRolePlan() {
  duckdb::hyleon::extension::InstallStatementParserExtension(
      duckdb::hyleon::extension::StatementParserExtension(HyleonRolePlan), HyleonRolePlan);
}

void RegisterHyleonRoleStatements([[maybe_unused]] ExtensionLoader& loader) {
  InitializeHyleonRolePlan();
}

}
