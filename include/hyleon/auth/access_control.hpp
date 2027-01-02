#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/pgwire/session_identity.hpp"

namespace hyleon::auth {

bool IsInternalSession(duckdb::ClientContext& context);
std::optional<::hyleon::metadata::RoleInfo> CurrentRole(duckdb::ClientContext& context);
std::optional<int64_t> CurrentRoleId(duckdb::ClientContext& context);
::hyleon::metadata::MetadataStore& RequireMetadataStore(duckdb::ClientContext& context);
bool IsSuperuser(duckdb::ClientContext& context);
void RequireSuperuser(duckdb::ClientContext& context, std::string_view action);
bool IsAllowedPragmaName(std::string_view raw_name);

std::vector<int64_t> EffectiveRoleIds(::hyleon::metadata::MetadataStore& store, int64_t role_id);
bool RoleHasPrivilege(::hyleon::metadata::MetadataStore& store, int64_t role_id,
                      std::string_view object_type, int64_t object_id, std::string_view privilege);
bool HasPrivilege(duckdb::ClientContext& context, std::string_view object_type, int64_t object_id,
                  std::string_view privilege);
bool IsObjectOwner(::hyleon::metadata::MetadataStore& store, int64_t role_id,
                   std::string_view object_type, int64_t object_id);
void RequirePrivilege(duckdb::ClientContext& context, std::string_view object_type,
                      int64_t object_id, std::string_view privilege, std::string_view action);
void RequireObjectOwner(duckdb::ClientContext& context, std::string_view object_type,
                        int64_t object_id, std::string_view action);
std::string_view DeletePrivilege(duckdb::ClientContext& context);

void AuthorizeBoundStatement(duckdb::PlannerExtensionInput& input,
                             duckdb::BoundStatement& statement);

class AuthorizationBypass final {
public:
  explicit AuthorizationBypass(duckdb::ClientContext& context);
  ~AuthorizationBypass();

  AuthorizationBypass(const AuthorizationBypass&) = delete;
  AuthorizationBypass& operator=(const AuthorizationBypass&) = delete;

private:
  duckdb::ClientContext& context_;
  bool previous_ = false;
};

}
