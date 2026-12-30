#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>

#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"

namespace hyleon::pgwire {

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

inline void SkipSqlTrivia(std::string_view sql, size_t& index) {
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
      while (index + 1 < sql.size() && (sql[index] != '*' || sql[index + 1] != '/')) {
        index++;
      }
      index = index + 1 < sql.size() ? index + 2 : sql.size();
      continue;
    }
    break;
  }
}

inline std::string ReadSqlIdentifier(std::string_view sql, size_t& index) {
  SkipSqlTrivia(sql, index);
  std::string value;
  if (index < sql.size() && sql[index] == '"') {
    index++;
    while (index < sql.size()) {
      if (sql[index] == '"') {
        if (index + 1 < sql.size() && sql[index + 1] == '"') {
          value.push_back('"');
          index += 2;
          continue;
        }
        index++;
        break;
      }
      value.push_back(sql[index++]);
    }
  } else {
    while (index < sql.size()) {
      const auto character = static_cast<unsigned char>(sql[index]);
      if (std::isalnum(character) == 0 && character != '_') {
        break;
      }
      value.push_back(static_cast<char>(std::tolower(character)));
      index++;
    }
  }
  for (char& character : value) {
    character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  }
  return value;
}

inline bool IsTruncateStatement(std::string_view sql) {
  size_t index = 0;
  return ReadSqlIdentifier(sql, index) == "truncate";
}

struct PreparedTruncateState final : duckdb::ClientContextState {
  std::unordered_set<std::string> names;
};

inline constexpr const char* kPreparedTruncateKey = "hyleon_prepared_truncate";

inline bool ResolveTruncateStatement(duckdb::ClientContext& context, std::string_view sql) {
  size_t index = 0;
  const std::string first = ReadSqlIdentifier(sql, index);
  if (first == "truncate") {
    return true;
  }
  if (first == "prepare") {
    const std::string name = ReadSqlIdentifier(sql, index);
    int depth = 0;
    bool found_as = false;
    while (index < sql.size()) {
      SkipSqlTrivia(sql, index);
      if (index >= sql.size()) {
        break;
      }
      const char current = sql[index];
      if (current == '(') {
        depth++;
        index++;
        continue;
      }
      if (current == ')') {
        if (depth > 0) {
          depth--;
        }
        index++;
        continue;
      }
      if (current == '\'') {
        index++;
        while (index < sql.size()) {
          if (sql[index] == '\'') {
            if (index + 1 < sql.size() && sql[index + 1] == '\'') {
              index += 2;
              continue;
            }
            index++;
            break;
          }
          index++;
        }
        continue;
      }
      if (std::isalnum(static_cast<unsigned char>(current)) != 0 || current == '_' ||
          current == '"') {
        const std::string word = ReadSqlIdentifier(sql, index);
        if (depth == 0 && word == "as") {
          found_as = true;
          break;
        }
        continue;
      }
      index++;
    }
    if (!found_as || name.empty()) {
      return false;
    }
    const bool truncate = ReadSqlIdentifier(sql, index) == "truncate";
    auto& state =
        *context.registered_state->GetOrCreate<PreparedTruncateState>(kPreparedTruncateKey);
    if (truncate) {
      state.names.insert(name);
    } else {
      state.names.erase(name);
    }
    return truncate;
  }
  if (first == "execute") {
    const std::string name = ReadSqlIdentifier(sql, index);
    auto* state = context.registered_state->Get<PreparedTruncateState>(kPreparedTruncateKey).get();
    return state != nullptr && state->names.find(name) != state->names.end();
  }
  if (first == "deallocate") {
    std::string name = ReadSqlIdentifier(sql, index);
    if (name == "prepare") {
      name = ReadSqlIdentifier(sql, index);
    }
    auto* state = context.registered_state->Get<PreparedTruncateState>(kPreparedTruncateKey).get();
    if (state != nullptr && !name.empty()) {
      state->names.erase(name);
    }
    return false;
  }
  return false;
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
  TruncateStatementScope(TruncateStatementScope&&) = delete;
  TruncateStatementScope& operator=(TruncateStatementScope&&) = delete;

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
