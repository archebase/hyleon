#include "hyleon/auth/role_statements.hpp"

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
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "hyleon/auth/access_control.hpp"
#include "hyleon/extension/positional_arguments.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/scram.hpp"
#include "hyleon/pgwire/security_observability.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/sql/parser/parser_extension_plan.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::extension;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;
#include "auth/detail/role_statements_internal.hpp"

namespace hyleon::auth {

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
  return hyleon::sql::StatementParserExtension(HyleonRolePlan);
}

void InitializeHyleonRolePlan() {
  hyleon::sql::InstallStatementParserExtension(
      hyleon::sql::StatementParserExtension(HyleonRolePlan), HyleonRolePlan);
}

void RegisterHyleonRoleStatements([[maybe_unused]] ExtensionLoader& loader) {
  InitializeHyleonRolePlan();
}

}
