#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/hyleon.h"

#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "detail/hyleon_abi_internal.hpp"
#include "duckdb.h"
#include "duckdb.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "hyleon/pgwire/catalog_compat.hpp"
#include "hyleon/pgwire/scram.hpp"
#include "hyleon/pgwire/security_observability.hpp"
#include "hyleon/pgwire/session_identity.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::embedding::detail;
using namespace ::hyleon::pgwire;

struct CatalogCompatibilityState final : duckdb::ClientContextState {};

namespace {

struct RoleRecord {
  int64_t id = 0;
  std::string name;
  bool superuser = false;
  bool can_login = false;
  bool has_verifier = false;
  std::string verifier;
};

std::unique_ptr<duckdb::QueryResult> RunRoleQuery(duckdb::Connection& connection,
                                                  const std::string& sql,
                                                  duckdb::vector<duckdb::Value>& values) {
  auto prepared = connection.Prepare(sql);
  if (!prepared) {
    throw std::runtime_error("could not prepare the role query");
  }
  if (prepared->HasError()) {
    throw std::runtime_error(prepared->GetError());
  }
  auto result = prepared->Execute(values);
  if (!result) {
    throw std::runtime_error("the role query returned no result");
  }
  if (result->HasError()) {
    throw std::runtime_error(result->GetError());
  }
  return result;
}

bool ReadRoleRecord(duckdb::QueryResult& result, RoleRecord& role) {
  auto chunk = result.Fetch();
  if (!chunk || chunk->size() == 0) {
    return false;
  }
  const auto id = chunk->GetValue(0, 0);
  const auto name = chunk->GetValue(1, 0);
  const auto superuser = chunk->GetValue(2, 0);
  const auto can_login = chunk->GetValue(3, 0);
  const auto verifier = chunk->GetValue(4, 0);
  role.id = id.GetValue<int64_t>();
  role.name = name.GetValue<std::string>();
  role.superuser = superuser.GetValue<bool>();
  role.can_login = can_login.GetValue<bool>();
  role.has_verifier = !verifier.IsNull() && !verifier.GetValue<std::string>().empty();
  if (role.has_verifier) {
    role.verifier = verifier.GetValue<std::string>();
  }
  return true;
}

bool FindRole(duckdb::Connection& connection, const std::string& name, RoleRecord& role) {
  duckdb::vector<duckdb::Value> values;
  values.emplace_back(name);
  auto result = RunRoleQuery(connection,
                             "SELECT id, name, superuser, can_login, password_verifier FROM " +
                                 ::hyleon::common::detail::HelperFunctionSql("__hyleon_role_list") +
                                 "() WHERE name = ?",
                             values);
  return ReadRoleRecord(*result, role);
}

int64_t CountRoles(duckdb::Connection& connection) {
  duckdb::vector<duckdb::Value> values;
  auto result =
      RunRoleQuery(connection,
                   "SELECT count(*) FROM " +
                       ::hyleon::common::detail::HelperFunctionSql("__hyleon_role_list") + "()",
                   values);
  auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) {
    throw std::runtime_error("the role count query returned no row");
  }
  return chunk->GetValue(0, 0).GetValue<int64_t>();
}

std::string FirstSuperuserName(duckdb::Connection& connection) {
  duckdb::vector<duckdb::Value> values;
  auto result = RunRoleQuery(connection,
                             "SELECT name FROM " +
                                 ::hyleon::common::detail::HelperFunctionSql("__hyleon_role_list") +
                                 "() WHERE superuser ORDER BY id LIMIT 1",
                             values);
  auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) {
    return {};
  }
  return chunk->GetValue(0, 0).GetValue<std::string>();
}

void InstallEmbeddedCatalogCompatibility(duckdb::Connection& connection,
                                         duckdb::ClientContext& context,
                                         const std::string& role_name) {
  if (context.registered_state->Get<CatalogCompatibilityState>("hyleon_catalog_compat_installed") !=
      nullptr) {
    return;
  }
  auto present = connection.Query(
      "SELECT count(*) FROM duckdb_views() WHERE schema_name = 'pg_catalog' AND "
      "view_name = 'pg_roles'");
  if (present != nullptr && !present->HasError()) {
    auto chunk = present->Fetch();
    if (chunk != nullptr && chunk->size() > 0 && chunk->GetValue(0, 0).GetValue<int64_t>() > 0) {
      (void)context.registered_state->GetOrCreate<CatalogCompatibilityState>(
          "hyleon_catalog_compat_installed");
      return;
    }
  }
  std::string owner = FirstSuperuserName(connection);
  if (owner.empty()) {
    owner = role_name;
  }
  std::string error;
  if (!::hyleon::pgwire::InstallCatalogCompatibility(connection, owner, error)) {
    throw std::runtime_error("could not install PostgreSQL compatibility catalog: " + error);
  }
  (void)context.registered_state->GetOrCreate<CatalogCompatibilityState>(
      "hyleon_catalog_compat_installed");
}

void BootstrapRole(duckdb::Connection& connection, const std::string& role,
                   const std::string& verifier) {
  duckdb::vector<duckdb::Value> values;
  values.emplace_back(role);
  values.emplace_back(verifier);
  auto result = RunRoleQuery(
      connection,
      "SELECT * FROM " + ::hyleon::common::detail::HelperFunctionSql("__hyleon_bootstrap_role") +
          "(?, ?)",
      values);
  (void)result;
}

void InstallIdentityMacros(duckdb::Connection& connection, const std::string& role) {
  const std::string identity = duckdb::SQLString::ToString(role);
  for (const char* const name : {"current_user", "current_role", "session_user"}) {
    const std::string sql =
        std::string("CREATE OR REPLACE TEMPORARY MACRO ") + name + "() AS " + identity;
    auto result = connection.Query(sql);
    if (!result || result->HasError()) {
      throw std::runtime_error(result ? result->GetError() : "could not install the session role");
    }
  }
}

}

extern "C" {

int hyleon_authenticate(hyleon_handle* handle, const char* role, const char* password, char** err) {
  return AbiBoundary<int>(
      "hyleon_authenticate", handle != nullptr ? handle->state.get() : nullptr, err, 1,
      [&]() -> int {
        ClearPointer(err);
        hyleon_handle_state* const state = handle != nullptr ? handle->state.get() : nullptr;
        if (handle == nullptr || role == nullptr || password == nullptr) {
          RecordError(state, err, "hyleon_authenticate: handle, role and password are required");
          return 1;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          RecordError(state, err, "hyleon_authenticate: the connection is closed");
          return 1;
        }
        duckdb::Connection* const connection = ConnectionOf(handle);
        duckdb::ClientContext* const context = ContextOf(handle);
        if (connection == nullptr || context == nullptr) {
          RecordError(state, err, "hyleon_authenticate: the connection has no context");
          return 1;
        }
        const std::string role_name(role);
        const std::string password_text(password);
        const auto log_failure = [&](std::string_view sqlstate) {
          ::hyleon::pgwire::LogAuthEvent(false, role_name, "scram-sha-256", "embedded", sqlstate);
        };
        if (role_name.empty()) {
          log_failure("28000");
          RecordError(state, err, "hyleon_authenticate: 28000: role is required");
          return 1;
        }
        if (password_text.empty()) {
          log_failure("28P01");
          RecordError(state, err, "hyleon_authenticate: 28P01: password is required");
          return 1;
        }
        RoleRecord found;
        try {
          {
            AdminGuard guard(*context);
            if (!FindRole(*connection, role_name, found)) {
              if (CountRoles(*connection) != 0) {
                throw std::runtime_error("28000: role \"" + role_name + "\" does not exist");
              }
              const std::string verifier = ::hyleon::pgwire::GenerateScramVerifier(password_text);
              BootstrapRole(*connection, role_name, verifier);
              if (!FindRole(*connection, role_name, found)) {
                throw std::runtime_error("28000: role \"" + role_name +
                                         "\" does not exist after bootstrap");
              }
            }
          }
          if (!found.can_login) {
            throw std::runtime_error("28000: role \"" + role_name + "\" is not allowed to log in");
          }
          if (!found.has_verifier ||
              !::hyleon::pgwire::VerifyScramPassword(found.verifier, password_text)) {
            throw std::runtime_error("28P01: password authentication failed for role \"" +
                                     role_name + "\"");
          }
          {
            AdminGuard guard(*context);
            InstallIdentityMacros(*connection, role_name);
            InstallEmbeddedCatalogCompatibility(*connection, *context, role_name);
          }
        } catch (const std::exception& error) {
          const std::string_view message(error.what());
          log_failure(message.find("28P01") != std::string_view::npos ? "28P01" : "28000");
          throw;
        }
        ::hyleon::pgwire::InstallSessionIdentity(*context, found.id, role_name, found.superuser);
        ::hyleon::pgwire::LogAuthEvent(true, role_name, "scram-sha-256", "embedded", "00000");
        RecordSuccessWithSlot(state, err);
        return 0;
      });
}
}
