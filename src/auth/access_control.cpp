#include "duckdb/planner/planner_extension.hpp"

#include "hyleon/auth/access_control.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/planner/operator/logical_attach.hpp"
#include "duckdb/planner/operator/logical_connect.hpp"
#include "duckdb/planner/operator/logical_copy_database.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/planner/operator/logical_create_secret.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_detach.hpp"
#include "duckdb/planner/operator/logical_disconnect.hpp"
#include "duckdb/planner/operator/logical_drop.hpp"
#include "duckdb/planner/operator/logical_execute.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_export.hpp"
#include "duckdb/planner/operator/logical_external_resource.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_load.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_pragma.hpp"
#include "duckdb/planner/operator/logical_prepare.hpp"
#include "duckdb/planner/operator/logical_reset.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_update_extensions.hpp"
#include "duckdb/planner/operator/logical_vacuum.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/security_observability.hpp"
#include "hyleon/pgwire/session_identity.hpp"

using namespace hyleon::storage;
using namespace ::duckdb;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;
#include "detail/access_control_detail.hpp"

namespace hyleon::auth {

using duckdb::ClientContext;
using duckdb::PermissionException;
using ::hyleon::metadata::CatalogInfo;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::RoleInfo;
using ::hyleon::metadata::SchemaInfo;
using ::hyleon::metadata::TableInfo;

bool StartsWith(const std::string& text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void ValidateObjectType(std::string_view object_type) {
  if (object_type != "catalog" && object_type != "schema" && object_type != "table") {
    throw PermissionException("permission denied: unknown privilege object type '" +
                              std::string(object_type) + "'");
  }
}

PermissionException Denied(const std::string& message) {
  return PermissionException("permission denied: " + message);
}

struct AuthorizationStatementState final : duckdb::ClientContextState {
  std::string statement;
  bool bypass_authorization = false;
};

constexpr const char* kAuthorizationStatementKey = "hyleon_authorization_statement";

std::string AuthorizationRoleName(ClientContext& context) {
  const auto* identity = FindSessionIdentity(context);
  if (identity != nullptr && !identity->role_name.empty()) {
    return identity->role_name;
  }
  return "internal";
}

std::string CurrentAuthorizationStatement(ClientContext& context) {
  auto* state =
      context.registered_state->Get<AuthorizationStatementState>(kAuthorizationStatementKey).get();
  return state != nullptr ? state->statement : std::string();
}

void LogDenial(ClientContext& context, std::string_view role_name, std::string_view object_type,
               int64_t object_id, std::string_view privilege) {
  const std::string role =
      role_name.empty() ? AuthorizationRoleName(context) : std::string(role_name);
  ::hyleon::pgwire::LogAuthorizationDenied(role, object_type, object_id, privilege,
                                           CurrentAuthorizationStatement(context));
}

[[noreturn]] void ThrowDenied(ClientContext& context, std::string_view role_name,
                              std::string_view object_type, int64_t object_id,
                              std::string_view privilege, const std::string& message) {
  LogDenial(context, role_name, object_type, object_id, privilege);
  throw Denied(message);
}

std::optional<RoleInfo> ResolveSessionRole(ClientContext& context, MetadataStore& store) {
  const auto* identity = FindSessionIdentity(context);
  if (identity == nullptr || !identity->authenticated) {
    return std::nullopt;
  }
  RoleInfo role;
  if (!store.GetRoleById(identity->role_id, role)) {
    return std::nullopt;
  }
  if (!role.can_login) {
    return std::nullopt;
  }
  return role;
}

RoleInfo RequireSessionRole(ClientContext& context, MetadataStore& store, std::string_view action) {
  const auto* identity = FindSessionIdentity(context);
  if (identity == nullptr || !identity->authenticated) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "SESSION");
    throw Denied(std::string(action) + " requires an authenticated session");
  }
  RoleInfo role;
  if (!store.GetRoleById(identity->role_id, role)) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "SESSION");
    throw Denied(std::string(action) + " is refused because the session role no longer exists");
  }
  if (!role.can_login) {
    LogDenial(context, role.name, "operation", 0, "SESSION");
    throw Denied(std::string(action) + " is refused because the session role cannot log in");
  }
  return role;
}

[[noreturn]] void ThrowStateDenied(const AuthorizationState& state, std::string_view object_type,
                                   int64_t object_id, std::string_view privilege,
                                   const std::string& message) {
  ::hyleon::pgwire::LogAuthorizationDenied(state.role_name, object_type, object_id, privilege,
                                           state.statement);
  throw Denied(message);
}

bool EffectiveRolesContain(const std::vector<int64_t>& roles, int64_t role_id) {
  return std::find(roles.begin(), roles.end(), role_id) != roles.end();
}

bool CheckExplicitPrivilege(MetadataStore& store, const std::vector<int64_t>& effective_roles,
                            std::string_view object_type, int64_t object_id,
                            std::string_view privilege) {
  const std::string wanted = ::hyleon::common::UnfoldAscii(privilege);
  return std::ranges::any_of(store.ListPrivileges(object_type, object_id), [&](const auto& entry) {
    return ::hyleon::common::UnfoldAscii(entry.privilege) == wanted &&
           EffectiveRolesContain(effective_roles, entry.role_id);
  });
}

bool IsInternalSession(ClientContext& context) {
  const auto* identity = FindSessionIdentity(context);
  if (identity == nullptr) {
    return true;
  }
  if (identity->admin) {
    return true;
  }
  if (identity->authenticated && identity->role_id <= 0) {
    return true;
  }
  return false;
}

std::optional<RoleInfo> CurrentRole(ClientContext& context) {
  if (IsInternalSession(context)) {
    return std::nullopt;
  }
  auto& store = RequireMetadataStore(context);
  return ResolveSessionRole(context, store);
}

std::optional<int64_t> CurrentRoleId(ClientContext& context) {
  const auto role = CurrentRole(context);
  if (!role) {
    return std::nullopt;
  }
  return role->id;
}

MetadataStore& RequireMetadataStore(ClientContext& context) {
  try {
    if (!hyleon::storage::MetadataStoreConfigured(context)) {
      throw PermissionException("permission denied: the metadata store is not configured");
    }
    return hyleon::storage::GetAuthMetadataStore(context);
  } catch (const PermissionException&) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "METADATA");
    throw;
  } catch (const std::exception& error) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "METADATA");
    throw PermissionException("permission denied: the metadata store is unavailable: " +
                              std::string(error.what()));
  }
}

bool IsSuperuser(ClientContext& context) {
  if (IsInternalSession(context)) {
    return true;
  }
  const auto role = CurrentRole(context);
  return role && role->superuser;
}

void RequireSuperuser(ClientContext& context, std::string_view action) {
  if (IsInternalSession(context)) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = RequireSessionRole(context, store, action);
  if (role.superuser) {
    return;
  }
  ThrowDenied(context, role.name, "operation", 0, "SUPERUSER",
              std::string(action) + " requires a superuser");
}

std::vector<int64_t> EffectiveRoleIds(MetadataStore& store, int64_t role_id) {
  std::vector<int64_t> result;
  if (role_id <= 0) {
    return result;
  }
  const auto members = store.ListRoleMembers();
  std::unordered_set<int64_t> seen;
  std::vector<int64_t> pending{role_id};
  for (size_t index = 0; index < pending.size(); index++) {
    const int64_t current = pending[index];
    if (current <= 0 || !seen.insert(current).second) {
      continue;
    }
    result.push_back(current);
    for (const auto& member : members) {
      if (member.member_id == current) {
        pending.push_back(member.role_id);
      }
    }
  }
  return result;
}

bool RoleHasPrivilege(MetadataStore& store, int64_t role_id, std::string_view object_type,
                      int64_t object_id, std::string_view privilege) {
  ValidateObjectType(object_type);
  if (role_id <= 0) {
    return false;
  }
  const auto effective_roles = EffectiveRoleIds(store, role_id);
  return CheckExplicitPrivilege(store, effective_roles, object_type, object_id, privilege);
}

bool HasPrivilege(ClientContext& context, std::string_view object_type, int64_t object_id,
                  std::string_view privilege) {
  ValidateObjectType(object_type);
  if (IsInternalSession(context)) {
    return true;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = ResolveSessionRole(context, store);
  if (!role) {
    return false;
  }
  if (role->superuser) {
    return true;
  }
  if (IsObjectOwner(store, role->id, object_type, object_id)) {
    return true;
  }
  return RoleHasPrivilege(store, role->id, object_type, object_id, privilege);
}

bool IsObjectOwner(MetadataStore& store, int64_t role_id, std::string_view object_type,
                   int64_t object_id) {
  ValidateObjectType(object_type);
  if (role_id <= 0) {
    return false;
  }
  const auto effective_roles = EffectiveRoleIds(store, role_id);
  const auto owns = [&](int64_t owner_id) {
    return owner_id > 0 && std::find(effective_roles.begin(), effective_roles.end(), owner_id) !=
                               effective_roles.end();
  };
  if (object_type == "catalog") {
    CatalogInfo catalog;
    return store.GetCatalogById(object_id, catalog) && owns(catalog.owner_id);
  }
  if (object_type == "schema") {
    SchemaInfo schema;
    return store.GetSchemaById(object_id, schema) && owns(schema.owner_id);
  }
  TableInfo table;
  return store.GetTableById(object_id, table) && owns(table.owner_id);
}

void RequireRuntimeTableSchemaUsage(ClientContext& context, MetadataStore& store, int64_t table_id,
                                    std::string_view action) {
  TableInfo table;
  if (store.GetTableById(table_id, table) && table.schema_id > 0) {
    RequirePrivilege(context, "schema", table.schema_id, "USAGE", action);
  }
}

std::optional<RoleInfo> AuthorizeObjectAccess(ClientContext& context, std::string_view object_type,
                                              int64_t object_id, std::string_view action) {
  ValidateObjectType(object_type);
  if (IsInternalSession(context)) {
    return std::nullopt;
  }
  auto& store = RequireMetadataStore(context);
  RoleInfo role = RequireSessionRole(context, store, action);
  if (role.superuser) {
    return std::nullopt;
  }
  if (object_type == "table") {
    RequireRuntimeTableSchemaUsage(context, store, object_id, action);
  }
  if (IsObjectOwner(store, role.id, object_type, object_id)) {
    return std::nullopt;
  }
  return role;
}

void RequirePrivilege(ClientContext& context, std::string_view object_type, int64_t object_id,
                      std::string_view privilege, std::string_view action) {
  const auto role = AuthorizeObjectAccess(context, object_type, object_id, action);
  if (!role) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  if (RoleHasPrivilege(store, role->id, object_type, object_id, privilege)) {
    return;
  }
  const std::string privilege_text = ::hyleon::common::UnfoldAscii(privilege);
  ThrowDenied(context, role->name, object_type, object_id, privilege_text,
              std::string(action) + " requires " + privilege_text + " privilege on " +
                  std::string(object_type) + " " + std::to_string(object_id));
}

void RequireObjectOwner(ClientContext& context, std::string_view object_type, int64_t object_id,
                        std::string_view action) {
  const auto role = AuthorizeObjectAccess(context, object_type, object_id, action);
  if (!role) {
    return;
  }
  ThrowDenied(context, role->name, object_type, object_id, "OWNER",
              std::string(action) + " requires ownership of " + std::string(object_type) + " " +
                  std::to_string(object_id));
}

std::string_view DeletePrivilege(ClientContext& context) {
  const auto* identity = FindSessionIdentity(context);
  return identity != nullptr && identity->truncate_statement ? "TRUNCATE" : "DELETE";
}

bool IsTransactionEndText(std::string_view text) {
  while (!text.empty() &&
         (std::isspace(static_cast<unsigned char>(text.front())) != 0 || text.front() == ';')) {
    text.remove_prefix(1);
  }
  std::size_t end = 0;
  while (end < text.size() && std::isalpha(static_cast<unsigned char>(text[end])) != 0) {
    end++;
  }
  const auto word = ::hyleon::common::FoldAscii(text.substr(0, end));
  if (word != "commit" && word != "end" && word != "rollback" && word != "abort") {
    return false;
  }
  while (end < text.size() &&
         (std::isspace(static_cast<unsigned char>(text[end])) != 0 || text[end] == ';')) {
    end++;
  }
  if (end == text.size()) {
    return true;
  }
  auto rest = ::hyleon::common::FoldAscii(text.substr(end));
  while (!rest.empty() &&
         (std::isspace(static_cast<unsigned char>(rest.back())) != 0 || rest.back() == ';')) {
    rest.pop_back();
  }
  return rest.empty() || rest == "work" || rest == "transaction";
}

void AuthorizeBoundStatement(duckdb::PlannerExtensionInput& input,
                             duckdb::BoundStatement& statement) {
  auto& context = input.context;
  auto& statement_state = *context.registered_state->GetOrCreate<AuthorizationStatementState>(
      kAuthorizationStatementKey);
  if (statement_state.bypass_authorization) {
    return;
  }
  statement_state.statement = context.GetCurrentQuery();
  if (IsInternalSession(context)) {
    return;
  }
  if (IsTransactionEndText(statement_state.statement)) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = RequireSessionRole(context, store, "the statement");
  if (role.superuser) {
    return;
  }
  AuthorizationState state{&context,
                           &store,
                           role.id,
                           role.name,
                           EffectiveRoleIds(store, role.id),
                           {},
                           CurrentAuthorizationStatement(context)};
  AuthorizeBoundPlan(state, statement);
}

AuthorizationBypass::AuthorizationBypass(duckdb::ClientContext& context) : context_(context) {
  auto& state = *context.registered_state->GetOrCreate<AuthorizationStatementState>(
      kAuthorizationStatementKey);
  previous_ = state.bypass_authorization;
  state.bypass_authorization = true;
}

AuthorizationBypass::~AuthorizationBypass() {
  auto* state =
      context_.registered_state->Get<AuthorizationStatementState>(kAuthorizationStatementKey).get();
  if (state != nullptr) {
    state->bypass_authorization = previous_;
  }
}

}
