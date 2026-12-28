#include "hyleon/hyleon.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.h"
#include "duckdb.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "hyleon_internal.hpp"
#include "pgwire/catalog_compat.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/session_identity.hpp"

#ifndef HYLEON_SDK_VERSION
#define HYLEON_SDK_VERSION "unknown"
#endif

struct hyleon_handle_state {
  duckdb_arrow_options arrow_options = nullptr;
  std::string last_error;
  std::mutex mutex;
  std::atomic<bool> closed{false};

  hyleon_handle_state() = default;
  hyleon_handle_state(const hyleon_handle_state&) = delete;
  hyleon_handle_state& operator=(const hyleon_handle_state&) = delete;
  ~hyleon_handle_state() {
    if (arrow_options != nullptr) {
      duckdb_destroy_arrow_options(&arrow_options);
    }
  }
};

struct hyleon_handle {
  duckdb_database database = nullptr;
  duckdb_connection connection = nullptr;
  std::shared_ptr<hyleon_handle_state> state = std::make_shared<hyleon_handle_state>();
  std::string active_role;

  hyleon_handle() = default;
  hyleon_handle(const hyleon_handle&) = delete;
  hyleon_handle& operator=(const hyleon_handle&) = delete;
  ~hyleon_handle() {
    if (connection != nullptr) {
      duckdb_disconnect(&connection);
    }
    if (database != nullptr) {
      duckdb_close(&database);
    }
  }
};

struct hyleon_result {
  std::shared_ptr<hyleon_handle_state> state;
  duckdb_result result = {};
  bool finished = false;
};

struct hyleon_prepared {
  std::shared_ptr<hyleon_handle_state> state;
  hyleon_handle* handle = nullptr;
  duckdb_prepared_statement statement = nullptr;
  bool truncate_statement = false;
};

struct CatalogCompatibilityState final : duckdb::ClientContextState {};

namespace {

char* CopyString(const std::string& text) {
  auto* out = static_cast<char*>(std::malloc(text.size() + 1));
  if (out == nullptr) {
    return nullptr;
  }
  std::memcpy(out, text.c_str(), text.size() + 1);
  return out;
}

void RecordError(hyleon_handle_state* state, char** err, const std::string& message) {
  if (state != nullptr) {
    state->last_error = message;
  }
  if (err != nullptr) {
    *err = CopyString(message);
  }
}

void RecordSuccess(hyleon_handle_state* state) {
  if (state != nullptr) {
    state->last_error.clear();
  }
}

void RecordSuccessWithSlot(hyleon_handle_state* state, char** err) {
  RecordSuccess(state);
  if (err != nullptr) {
    *err = nullptr;
  }
}

template <class BODY>
void GuardAbiVoid(BODY&& body) {
  try {
    body();
  } catch (...) {
  }
}

template <class POINTER>
void ClearPointer(POINTER* out) {
  if (out == nullptr) {
    return;
  }
  GuardAbiVoid([&]() { *out = nullptr; });
}

template <class FALLBACK, class BODY>
FALLBACK AbiBoundary(const char* operation, hyleon_handle_state* state, char** err,
                     FALLBACK failure, BODY&& body) {
  return hyleon::detail::AbiBoundary(
      operation, [&](const std::string& message) { RecordError(state, err, message); }, failure,
      std::forward<BODY>(body));
}

template <class FALLBACK, class BODY>
auto GuardAbiQuiet(FALLBACK failure, BODY&& body) -> decltype(body()) {
  try {
    return body();
  } catch (...) {
    return failure;
  }
}

std::string TakeErrorMessage(duckdb_error_data error_data) {
  std::string message;
  if (duckdb_error_data_has_error(error_data)) {
    const char* text = duckdb_error_data_message(error_data);
    if (text != nullptr) {
      message = text;
    }
  }
  duckdb_destroy_error_data(&error_data);
  return message;
}

void DestroyDataChunk(duckdb_data_chunk* chunk) {
  duckdb_destroy_data_chunk(chunk);
}

int RecordBindState(hyleon_handle_state* state, duckdb_state status, const char* operation,
                    uint64_t index) {
  if (status != DuckDBError) {
    return 0;
  }
  if (state != nullptr) {
    state->last_error =
        std::string(operation) + ": could not bind parameter " + std::to_string(index);
  }
  return 1;
}

int RefuseBind(hyleon_handle_state* state, const char* operation, const std::string& reason) {
  RecordError(state, nullptr, std::string(operation) + ": " + reason);
  return 1;
}

struct BindOutcome {
  bool refused;
  duckdb_state status;

  [[nodiscard]] static BindOutcome Bound(duckdb_state status) {
    return {false, status};
  }
  [[nodiscard]] static BindOutcome Refused() {
    return {true, DuckDBError};
  }
};

template <class BIND>
int BindParameter(hyleon_prepared* prepared, const char* operation, uint64_t index, BIND&& bind) {
  return AbiBoundary<int>(
      operation, prepared != nullptr ? prepared->state.get() : nullptr, nullptr, 1, [&]() -> int {
        if (prepared == nullptr) {
          return 1;
        }
        hyleon_handle_state* const state = prepared->state.get();
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          return RefuseBind(state, operation, "the connection is closed");
        }
        const BindOutcome outcome = bind(state, prepared->statement, index);
        if (outcome.refused) {
          return 1;
        }
        const int bound = RecordBindState(state, outcome.status, operation, index);
        if (bound != 0) {
          return bound;
        }
        RecordSuccess(state);
        return 0;
      });
}

bool ApplyConfigOption(duckdb_config config, const char* name, const char* value, char** err) {
  if (duckdb_set_config(config, name, value) != DuckDBError) {
    return true;
  }
  RecordError(nullptr, err,
              std::string("hyleon_open: could not set ") + name + " to \"" + value + "\"");
  return false;
}

duckdb::Connection* ConnectionOf(hyleon_handle* handle) {
  return reinterpret_cast<duckdb::Connection*>(handle->connection);
}

duckdb::ClientContext* ContextOf(hyleon_handle* handle) {
  duckdb::Connection* const connection = ConnectionOf(handle);
  return connection != nullptr && connection->context != nullptr ? connection->context.get()
                                                                 : nullptr;
}

class AdminGuard {
public:
  explicit AdminGuard(duckdb::ClientContext& context)
      : identity_(hyleon::auth::FindSessionIdentity(context)) {
    if (identity_ != nullptr) {
      previous_admin_ = identity_->admin;
      identity_->admin = true;
    }
  }

  AdminGuard(const AdminGuard&) = delete;
  AdminGuard& operator=(const AdminGuard&) = delete;

  ~AdminGuard() {
    if (identity_ != nullptr) {
      identity_->admin = previous_admin_;
    }
  }

private:
  hyleon::auth::SessionIdentity* identity_ = nullptr;
  bool previous_admin_ = false;
};

bool IsAuthenticated(hyleon_handle* handle) {
  duckdb::ClientContext* const context = ContextOf(handle);
  if (context == nullptr) {
    return false;
  }
  const hyleon::auth::SessionIdentity* const identity = hyleon::auth::FindSessionIdentity(*context);
  return identity != nullptr && identity->authenticated;
}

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
                             "SELECT id, name, superuser, can_login, password_verifier FROM "
                             "__hyleon_role_list() WHERE name = ?",
                             values);
  return ReadRoleRecord(*result, role);
}

int64_t CountRoles(duckdb::Connection& connection) {
  duckdb::vector<duckdb::Value> values;
  auto result = RunRoleQuery(connection, "SELECT count(*) FROM __hyleon_role_list()", values);
  auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) {
    throw std::runtime_error("the role count query returned no row");
  }
  return chunk->GetValue(0, 0).GetValue<int64_t>();
}

std::string FirstSuperuserName(duckdb::Connection& connection) {
  duckdb::vector<duckdb::Value> values;
  auto result = RunRoleQuery(
      connection, "SELECT name FROM __hyleon_role_list() WHERE superuser ORDER BY id LIMIT 1",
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
  hyleon::pgwire::SetCatalogDisplaySource(hyleon::pgwire::CreateMetadataCatalogDisplaySource());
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
  if (!hyleon::pgwire::InstallCatalogCompatibility(connection, owner, error)) {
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
  auto result = RunRoleQuery(connection, "SELECT * FROM __hyleon_bootstrap_role(?, ?)", values);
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

}  // namespace

extern "C" {

hyleon_handle* hyleon_open(const char* db_path_or_null, int threads, const char* memory_limit,
                           const char* temp_directory, char** err) {
  ClearPointer(err);
  return AbiBoundary<hyleon_handle*>("hyleon_open", nullptr, err, nullptr, [&]() -> hyleon_handle* {
    duckdb_config config = nullptr;
    struct ConfigGuard {
      duckdb_config* config;
      ~ConfigGuard() {
        if (*config != nullptr) {
          duckdb_destroy_config(config);
        }
      }
    } const config_guard{&config};

    if (duckdb_create_config(&config) == DuckDBError) {
      RecordError(nullptr, err, "hyleon_open: duckdb_create_config failed");
      return nullptr;
    }
    if (threads > 0) {
      const std::string value = std::to_string(threads);
      if (!ApplyConfigOption(config, "threads", value.c_str(), err)) {
        return nullptr;
      }
    }
    if (memory_limit != nullptr && memory_limit[0] != '\0' &&
        !ApplyConfigOption(config, "memory_limit", memory_limit, err)) {
      return nullptr;
    }
    if (temp_directory != nullptr && temp_directory[0] != '\0' &&
        !ApplyConfigOption(config, "temp_directory", temp_directory, err)) {
      return nullptr;
    }
    if (!ApplyConfigOption(config, "allow_unsigned_extensions", "true", err)) {
      return nullptr;
    }

    std::unique_ptr<hyleon_handle> handle(new hyleon_handle());
    const char* path =
        (db_path_or_null != nullptr && db_path_or_null[0] != '\0') ? db_path_or_null : nullptr;
    char* open_error = nullptr;
    if (duckdb_open_ext(path, &handle->database, config, &open_error) == DuckDBError) {
      std::string message = "hyleon_open: duckdb_open_ext failed";
      if (open_error != nullptr) {
        message += ": ";
        message += open_error;
        duckdb_free(open_error);
      }
      RecordError(nullptr, err, message);
      return nullptr;
    }
    if (duckdb_connect(handle->database, &handle->connection) == DuckDBError) {
      RecordError(nullptr, err, "hyleon_open: duckdb_connect failed");
      return nullptr;
    }
    if (handle->connection == nullptr) {
      RecordError(nullptr, err, "hyleon_open: duckdb_connect returned no connection");
      return nullptr;
    }
    duckdb_connection_get_arrow_options(handle->connection, &handle->state->arrow_options);
    return handle.release();
  });
}

void hyleon_close(hyleon_handle* handle) {
  GuardAbiVoid([&]() {
    if (handle == nullptr) {
      return;
    }
    if (!handle->active_role.empty()) {
      hyleon::pgwire::RecordConnectionClose(handle->active_role);
      handle->active_role.clear();
    }
    handle->state->closed.store(true, std::memory_order_release);
    delete handle;
  });
}

int hyleon_execute_setup(hyleon_handle* handle, const char* sql, char** err) {
  return AbiBoundary<int>(
      "hyleon_execute_setup", handle != nullptr ? handle->state.get() : nullptr, err, 1,
      [&]() -> int {
        ClearPointer(err);
        hyleon_handle_state* const state = handle != nullptr ? handle->state.get() : nullptr;
        if (handle == nullptr || sql == nullptr) {
          RecordError(state, err, "hyleon_execute_setup: handle and sql are required");
          return 1;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          RecordError(state, err, "hyleon_execute_setup: the connection is closed");
          return 1;
        }
        duckdb::ClientContext* const context = ContextOf(handle);
        if (context == nullptr) {
          RecordError(state, err, "hyleon_execute_setup: the connection has no context");
          return 1;
        }
        AdminGuard guard(*context);
        duckdb_result result = {};
        if (duckdb_query(handle->connection, sql, &result) == DuckDBError) {
          const char* text = duckdb_result_error(&result);
          RecordError(state, err, hyleon::detail::OperationErrorText("hyleon_execute_setup", text));
          duckdb_destroy_result(&result);
          return 1;
        }
        duckdb_destroy_result(&result);
        RecordSuccess(state);
        return 0;
      });
}

int hyleon_query_begin_setup(hyleon_handle* handle, const char* sql, hyleon_result** out,
                             char** err) {
  return AbiBoundary<int>(
      "hyleon_query_begin_setup", handle != nullptr ? handle->state.get() : nullptr, err, 1,
      [&]() -> int {
        ClearPointer(err);
        ClearPointer(out);
        hyleon_handle_state* const state = handle != nullptr ? handle->state.get() : nullptr;
        if (handle == nullptr || sql == nullptr || out == nullptr) {
          RecordError(state, err, "hyleon_query_begin_setup: handle, sql and out are required");
          return 1;
        }
        auto* result = new hyleon_result();
        result->state = handle->state;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          RecordError(state, err, "hyleon_query_begin_setup: the connection is closed");
          delete result;
          return 1;
        }
        duckdb::ClientContext* const context = ContextOf(handle);
        if (context == nullptr) {
          RecordError(state, err, "hyleon_query_begin_setup: the connection has no context");
          delete result;
          return 1;
        }
        AdminGuard guard(*context);
        if (duckdb_query(handle->connection, sql, &result->result) == DuckDBError) {
          const char* text = duckdb_result_error(&result->result);
          RecordError(state, err,
                      hyleon::detail::OperationErrorText("hyleon_query_begin_setup", text));
          duckdb_destroy_result(&result->result);
          delete result;
          return 1;
        }
        RecordSuccess(state);
        *out = result;
        return 0;
      });
}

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
          hyleon::pgwire::LogAuthEvent(false, role_name, "scram-sha-256", "embedded", sqlstate);
          hyleon::pgwire::RecordAuthFailure();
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
              const std::string verifier = hyleon::pgwire::GenerateScramVerifier(password_text);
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
              !hyleon::pgwire::VerifyScramPassword(found.verifier, password_text)) {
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
        hyleon::auth::InstallSessionIdentity(*context, found.id, role_name, found.superuser);
        if (!handle->active_role.empty()) {
          hyleon::pgwire::RecordConnectionClose(handle->active_role);
        }
        handle->active_role = role_name;
        hyleon::pgwire::RecordConnectionOpen(role_name);
        hyleon::pgwire::LogAuthEvent(true, role_name, "scram-sha-256", "embedded", "00000");
        hyleon::pgwire::RecordAuthSuccess();
        RecordSuccessWithSlot(state, err);
        return 0;
      });
}

int hyleon_execute(hyleon_handle* handle, const char* sql, char** err) {
  return AbiBoundary<int>(
      "hyleon_execute", handle != nullptr ? handle->state.get() : nullptr, err, 1, [&]() -> int {
        ClearPointer(err);
        hyleon_handle_state* const state = handle != nullptr ? handle->state.get() : nullptr;
        if (handle == nullptr || sql == nullptr) {
          RecordError(state, err, "hyleon_execute: handle and sql are required");
          return 1;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          RecordError(state, err, "hyleon_execute: the connection is closed");
          return 1;
        }
        if (!IsAuthenticated(handle)) {
          RecordError(state, err, "hyleon_execute: authentication is required");
          return 1;
        }
        duckdb_result result = {};
        duckdb::ClientContext* const context = ContextOf(handle);
        std::optional<hyleon::auth::TruncateStatementScope> truncate_scope;
        if (context != nullptr) {
          truncate_scope.emplace(*context, hyleon::auth::IsTruncateStatement(sql));
        }
        if (duckdb_query(handle->connection, sql, &result) == DuckDBError) {
          const char* text = duckdb_result_error(&result);
          RecordError(state, err, hyleon::detail::OperationErrorText("hyleon_execute", text));
          duckdb_destroy_result(&result);
          return 1;
        }
        duckdb_destroy_result(&result);
        RecordSuccess(state);
        return 0;
      });
}

int hyleon_query_begin(hyleon_handle* handle, const char* sql, hyleon_result** out, char** err) {
  return AbiBoundary<int>(
      "hyleon_query_begin", handle != nullptr ? handle->state.get() : nullptr, err, 1,
      [&]() -> int {
        ClearPointer(err);
        ClearPointer(out);
        hyleon_handle_state* const state = handle != nullptr ? handle->state.get() : nullptr;
        if (handle == nullptr || sql == nullptr || out == nullptr) {
          RecordError(state, err, "hyleon_query_begin: handle, sql and out are required");
          return 1;
        }
        auto* result = new hyleon_result();
        result->state = handle->state;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          RecordError(state, err, "hyleon_query_begin: the connection is closed");
          delete result;
          return 1;
        }
        if (!IsAuthenticated(handle)) {
          RecordError(state, err, "hyleon_query_begin: authentication is required");
          delete result;
          return 1;
        }
        duckdb::ClientContext* const context = ContextOf(handle);
        std::optional<hyleon::auth::TruncateStatementScope> truncate_scope;
        if (context != nullptr) {
          truncate_scope.emplace(*context, hyleon::auth::IsTruncateStatement(sql));
        }
        if (duckdb_query(handle->connection, sql, &result->result) == DuckDBError) {
          const char* text = duckdb_result_error(&result->result);
          RecordError(state, err, hyleon::detail::OperationErrorText("hyleon_query_begin", text));
          duckdb_destroy_result(&result->result);
          delete result;
          return 1;
        }
        RecordSuccess(state);
        *out = result;
        return 0;
      });
}

int hyleon_result_next_batch(hyleon_result* result, struct ArrowSchema** out_schema,
                             struct ArrowArray** out_array, char** err) {
  return AbiBoundary<int>(
      "hyleon_result_next_batch", result != nullptr ? result->state.get() : nullptr, err, -1,
      [&]() -> int {
        ClearPointer(err);
        if (out_schema != nullptr) {
          *out_schema = nullptr;
        }
        if (out_array != nullptr) {
          *out_array = nullptr;
        }
        hyleon_handle_state* const state = result != nullptr ? result->state.get() : nullptr;
        if (result == nullptr || out_schema == nullptr || out_array == nullptr) {
          RecordError(state, err, "hyleon_result_next_batch: result and out pointers are required");
          return -1;
        }
        if (state->closed.load(std::memory_order_acquire)) {
          result->finished = true;
          RecordError(state, err, "hyleon_result_next_batch: the connection is closed");
          return -1;
        }
        if (result->finished) {
          RecordSuccess(state);
          return 0;
        }
        duckdb_data_chunk chunk = duckdb_fetch_chunk(result->result);
        if (chunk == nullptr) {
          const char* text = duckdb_result_error(&result->result);
          result->finished = true;
          if (text != nullptr) {
            RecordError(state, err,
                        hyleon::detail::OperationErrorText("hyleon_result_next_batch", text));
            return -1;
          }
          RecordSuccess(state);
          return 0;
        }

        const idx_t column_count = duckdb_column_count(&result->result);
        std::vector<duckdb_logical_type> types(column_count);
        std::vector<const char*> names(column_count);
        for (idx_t column = 0; column < column_count; column++) {
          types[column] = duckdb_column_logical_type(&result->result, column);
          names[column] = duckdb_column_name(&result->result, column);
        }

        auto* schema = static_cast<struct ArrowSchema*>(std::calloc(1, sizeof(struct ArrowSchema)));
        auto* array = static_cast<struct ArrowArray*>(std::calloc(1, sizeof(struct ArrowArray)));
        if (schema == nullptr || array == nullptr) {
          for (auto& type : types) {
            duckdb_destroy_logical_type(&type);
          }
          DestroyDataChunk(&chunk);
          std::free(schema);
          std::free(array);
          RecordError(state, err, "hyleon_result_next_batch: out of memory");
          return -1;
        }

        std::string message = TakeErrorMessage(duckdb_to_arrow_schema(
            state->arrow_options, types.data(), names.data(), column_count, schema));
        for (auto& type : types) {
          duckdb_destroy_logical_type(&type);
        }
        if (!message.empty()) {
          DestroyDataChunk(&chunk);
          std::free(schema);
          std::free(array);
          RecordError(
              state, err,
              hyleon::detail::OperationErrorText("hyleon_result_next_batch", message.c_str()));
          return -1;
        }

        message = TakeErrorMessage(duckdb_data_chunk_to_arrow(state->arrow_options, chunk, array));
        DestroyDataChunk(&chunk);
        if (!message.empty()) {
          if (schema->release != nullptr) {
            schema->release(schema);
            schema->release = nullptr;
          }
          std::free(schema);
          if (array->release != nullptr) {
            array->release(array);
            array->release = nullptr;
          }
          std::free(array);
          RecordError(
              state, err,
              hyleon::detail::OperationErrorText("hyleon_result_next_batch", message.c_str()));
          return -1;
        }

        *out_schema = schema;
        *out_array = array;
        RecordSuccess(state);
        return 1;
      });
}

void hyleon_result_destroy(hyleon_result* result) {
  GuardAbiVoid([&]() {
    if (result == nullptr) {
      return;
    }
    duckdb_destroy_result(&result->result);
    delete result;
  });
}

int hyleon_prepare(hyleon_handle* handle, const char* sql, hyleon_prepared** out, char** err) {
  return AbiBoundary<int>(
      "hyleon_prepare", handle != nullptr ? handle->state.get() : nullptr, err, 1, [&]() -> int {
        ClearPointer(err);
        ClearPointer(out);
        hyleon_handle_state* const state = handle != nullptr ? handle->state.get() : nullptr;
        if (handle == nullptr || sql == nullptr || out == nullptr) {
          RecordError(state, err, "hyleon_prepare: handle, sql and out are required");
          return 1;
        }
        duckdb_prepared_statement statement = nullptr;
        {
          std::lock_guard<std::mutex> lock(state->mutex);
          if (state->closed.load(std::memory_order_acquire)) {
            RecordError(state, err, "hyleon_prepare: the connection is closed");
            return 1;
          }
          if (!IsAuthenticated(handle)) {
            RecordError(state, err, "hyleon_prepare: authentication is required");
            return 1;
          }
          duckdb::ClientContext* const context = ContextOf(handle);
          std::optional<hyleon::auth::TruncateStatementScope> truncate_scope;
          if (context != nullptr) {
            truncate_scope.emplace(*context, hyleon::auth::IsTruncateStatement(sql));
          }
          if (duckdb_prepare(handle->connection, sql, &statement) == DuckDBError) {
            const char* text = statement != nullptr ? duckdb_prepare_error(statement) : nullptr;
            RecordError(state, err, hyleon::detail::OperationErrorText("hyleon_prepare", text));
            if (statement != nullptr) {
              duckdb_destroy_prepare(&statement);
            }
            return 1;
          }
        }
        auto* prepared = new hyleon_prepared();
        prepared->state = handle->state;
        prepared->handle = handle;
        prepared->statement = statement;
        prepared->truncate_statement = hyleon::auth::IsTruncateStatement(sql);
        RecordSuccessWithSlot(state, err);
        *out = prepared;
        return 0;
      });
}

void hyleon_prepared_destroy(hyleon_prepared* prepared) {
  GuardAbiVoid([&]() {
    if (prepared == nullptr) {
      return;
    }
    if (prepared->statement != nullptr) {
      duckdb_destroy_prepare(&prepared->statement);
    }
    delete prepared;
  });
}

int hyleon_bind_null(hyleon_prepared* prepared, uint64_t index) {
  return BindParameter(
      prepared, "hyleon_bind_null", index,
      [](hyleon_handle_state*, duckdb_prepared_statement statement, uint64_t parameter) {
        return BindOutcome::Bound(duckdb_bind_null(statement, parameter));
      });
}

int hyleon_bind_bool(hyleon_prepared* prepared, uint64_t index, int value) {
  return BindParameter(
      prepared, "hyleon_bind_bool", index,
      [value](hyleon_handle_state*, duckdb_prepared_statement statement, uint64_t parameter) {
        return BindOutcome::Bound(duckdb_bind_boolean(statement, parameter, value != 0));
      });
}

int hyleon_bind_int64(hyleon_prepared* prepared, uint64_t index, int64_t value) {
  return BindParameter(
      prepared, "hyleon_bind_int64", index,
      [value](hyleon_handle_state*, duckdb_prepared_statement statement, uint64_t parameter) {
        return BindOutcome::Bound(duckdb_bind_int64(statement, parameter, value));
      });
}

int hyleon_bind_double(hyleon_prepared* prepared, uint64_t index, double value) {
  return BindParameter(
      prepared, "hyleon_bind_double", index,
      [value](hyleon_handle_state*, duckdb_prepared_statement statement, uint64_t parameter) {
        return BindOutcome::Bound(duckdb_bind_double(statement, parameter, value));
      });
}

int hyleon_bind_varchar(hyleon_prepared* prepared, uint64_t index, const char* value) {
  return BindParameter(
      prepared, "hyleon_bind_varchar", index,
      [value](hyleon_handle_state* state, duckdb_prepared_statement statement, uint64_t parameter) {
        if (value == nullptr) {
          RefuseBind(state, "hyleon_bind_varchar", "value is required");
          return BindOutcome::Refused();
        }
        return BindOutcome::Bound(duckdb_bind_varchar(statement, parameter, value));
      });
}

int hyleon_bind_blob(hyleon_prepared* prepared, uint64_t index, const void* data, uint64_t length) {
  return BindParameter(
      prepared, "hyleon_bind_blob", index,
      [data, length](hyleon_handle_state* state, duckdb_prepared_statement statement,
                     uint64_t parameter) {
        const void* bytes = data;
        if (bytes == nullptr) {
          if (length != 0) {
            RefuseBind(state, "hyleon_bind_blob",
                       "data is required for a blob of " + std::to_string(length) + " bytes");
            return BindOutcome::Refused();
          }
          bytes = "";
        }
        return BindOutcome::Bound(duckdb_bind_blob(statement, parameter, bytes, length));
      });
}

int hyleon_execute_prepared(hyleon_prepared* prepared, hyleon_result** out, char** err) {
  return AbiBoundary<int>(
      "hyleon_execute_prepared", prepared != nullptr ? prepared->state.get() : nullptr, err, 1,
      [&]() -> int {
        ClearPointer(err);
        ClearPointer(out);
        hyleon_handle_state* const state = prepared != nullptr ? prepared->state.get() : nullptr;
        if (prepared == nullptr || out == nullptr) {
          RecordError(state, err, "hyleon_execute_prepared: prepared and out are required");
          return 1;
        }
        auto* result = new hyleon_result();
        result->state = prepared->state;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          RecordError(state, err, "hyleon_execute_prepared: the connection is closed");
          delete result;
          return 1;
        }
        if (prepared->handle == nullptr || !IsAuthenticated(prepared->handle)) {
          RecordError(state, err, "hyleon_execute_prepared: authentication is required");
          delete result;
          return 1;
        }
        duckdb::ClientContext* const context = ContextOf(prepared->handle);
        std::optional<hyleon::auth::TruncateStatementScope> truncate_scope;
        if (context != nullptr) {
          truncate_scope.emplace(*context, prepared->truncate_statement);
        }
        if (duckdb_execute_prepared(prepared->statement, &result->result) == DuckDBError) {
          const char* text = duckdb_result_error(&result->result);
          RecordError(state, err,
                      hyleon::detail::OperationErrorText("hyleon_execute_prepared", text));
          duckdb_destroy_result(&result->result);
          delete result;
          return 1;
        }
        RecordSuccess(state);
        *out = result;
        return 0;
      });
}

const char* hyleon_version(void) {
  return GuardAbiQuiet<const char*>(nullptr, [&]() -> const char* {
    static std::once_flag once;
    static std::string version;
    std::call_once(once, [] {
      const char* engine = duckdb_library_version();
      version = std::string("hyleon/") + HYLEON_SDK_VERSION + " duckdb/" +
                (engine != nullptr ? engine : "unknown");
    });
    return version.c_str();
  });
}

const char* hyleon_last_error(hyleon_handle* handle) {
  return GuardAbiQuiet<const char*>("", [&]() -> const char* {
    if (handle == nullptr) {
      return "";
    }
    return handle->state->last_error.c_str();
  });
}

void hyleon_string_free(char* text) {
  GuardAbiVoid([&]() { std::free(text); });
}
}
