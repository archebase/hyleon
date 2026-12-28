#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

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
  bool truncate_statement = false;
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

inline bool IsTruncateStatement(std::string_view sql) {
  size_t index = 0;
  for (;;) {
    while (index < sql.size() && std::isspace(static_cast<unsigned char>(sql[index])) != 0) {
      index++;
    }
    if (index + 1 < sql.size() && sql[index] == '-' && sql[index + 1] == '-') {
      index += 2;
      while (index < sql.size() && sql[index] != '\n') {
        index++;
      }
      continue;
    }
    if (index + 1 < sql.size() && sql[index] == '/' && sql[index + 1] == '*') {
      index += 2;
      while (index + 1 < sql.size() && !(sql[index] == '*' && sql[index + 1] == '/')) {
        index++;
      }
      index = index + 1 < sql.size() ? index + 2 : sql.size();
      continue;
    }
    break;
  }
  constexpr std::string_view keyword = "truncate";
  if (index + keyword.size() > sql.size()) {
    return false;
  }
  for (size_t offset = 0; offset < keyword.size(); offset++) {
    if (static_cast<char>(std::tolower(static_cast<unsigned char>(sql[index + offset]))) !=
        keyword[offset]) {
      return false;
    }
  }
  const size_t after = index + keyword.size();
  if (after < sql.size()) {
    const unsigned char next = static_cast<unsigned char>(sql[after]);
    if (std::isalnum(next) != 0 || next == '_') {
      return false;
    }
  }
  return true;
}

class TruncateStatementScope {
public:
  TruncateStatementScope(duckdb::ClientContext& context, bool truncate)
      : identity_(FindSessionIdentity(context)) {
    if (identity_ != nullptr) {
      previous_ = identity_->truncate_statement;
      identity_->truncate_statement = truncate;
    }
  }

  TruncateStatementScope(const TruncateStatementScope&) = delete;
  TruncateStatementScope& operator=(const TruncateStatementScope&) = delete;

  ~TruncateStatementScope() {
    if (identity_ != nullptr) {
      identity_->truncate_statement = previous_;
    }
  }

private:
  SessionIdentity* identity_ = nullptr;
  bool previous_ = false;
};

}
