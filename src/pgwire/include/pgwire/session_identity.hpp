#pragma once

#include <cstdint>
#include <string>

#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"

namespace hyleon::auth {

inline constexpr const char* kSessionIdentityKey = "hyleon_session_identity";

struct SessionIdentity final : duckdb::ClientContextState {
  bool authenticated = false;
  bool admin = false;
  int64_t role_id = 0;
  std::string role_name;
  bool superuser = false;
};

inline SessionIdentity& GetSessionIdentity(duckdb::ClientContext& context) {
  return *context.registered_state->GetOrCreate<SessionIdentity>(kSessionIdentityKey);
}

inline SessionIdentity* FindSessionIdentity(duckdb::ClientContext& context) {
  return context.registered_state->Get<SessionIdentity>(kSessionIdentityKey).get();
}

inline void InstallSessionIdentity(duckdb::ClientContext& context, int64_t role_id,
                                   std::string role_name, bool superuser) {
  auto& state = GetSessionIdentity(context);
  state.authenticated = true;
  state.admin = false;
  state.role_id = role_id;
  state.role_name = std::move(role_name);
  state.superuser = superuser;
}

}
