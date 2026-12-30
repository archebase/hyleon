#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "duckdb/hyleon/auth/access_control.hpp"

namespace duckdb::hyleon::auth::detail {

std::string LowerAscii(std::string_view text);
std::string UpperAscii(std::string_view text);
bool StartsWith(const std::string& text, std::string_view prefix);
bool EndsWith(const std::string& text, std::string_view suffix);
duckdb::PermissionException Denied(const std::string& message);

struct AuthorizationState {
  duckdb::ClientContext* context;
  ::hyleon::metadata::MetadataStore* store;
  int64_t role_id = 0;
  std::string role_name;
  std::vector<int64_t> effective_roles;
  std::unordered_set<const duckdb::LogicalOperator*> visited;
  std::string statement;
};

[[noreturn]] void ThrowStateDenied(const AuthorizationState& state, std::string_view object_type,
                                   int64_t object_id, std::string_view privilege,
                                   const std::string& message);

bool CheckExplicitPrivilege(::hyleon::metadata::MetadataStore& store,
                            const std::vector<int64_t>& effective_roles,
                            std::string_view object_type, int64_t object_id,
                            std::string_view privilege);

void AuthorizeBoundPlan(AuthorizationState& state, const duckdb::BoundStatement& statement);

}
