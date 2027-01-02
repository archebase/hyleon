#include "hyleon/hyleon.h"

#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <atomic>
#include "c_api/detail/embedding_internal.hpp"
#include "detail/hyleon_abi_internal.hpp"
#include "duckdb.h"
#include "duckdb.hpp"
// NOLINTBEGIN(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc, cppcoreguidelines-pro-bounds-pointer-arithmetic)
using namespace ::hyleon::c_api;

#ifndef HYLEON_SDK_VERSION
#define HYLEON_SDK_VERSION "unknown"
#endif

extern "C" {

hyleon_handle* hyleon_open(const char* db_path_or_null, int threads, const char* memory_limit,
                           const char* temp_directory, char** err) {
  ClearPointer(err);
  return AbiBoundary<hyleon_handle*>("hyleon_open", nullptr, err, nullptr, [&]() -> hyleon_handle* {
    duckdb_config config = nullptr;
    struct ConfigGuard {
      duckdb_config* config;
      explicit ConfigGuard(duckdb_config* c) : config(c) {}
      ConfigGuard(const ConfigGuard&) = delete;
      ConfigGuard& operator=(const ConfigGuard&) = delete;
      ConfigGuard(ConfigGuard&&) = delete;
      ConfigGuard& operator=(ConfigGuard&&) = delete;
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

    auto handle = std::make_shared<HandleControl>();
    const char* const path =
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
    return RegisterHandle(std::move(handle));
  });
}

void hyleon_close(hyleon_handle* handle) {
  GuardAbiVoid([&]() {
    const std::shared_ptr<HandleControl> control = UnregisterHandle(handle);
    if (control == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> const lock(control->state->mutex);
    control->state->closed.store(true, std::memory_order_release);
  });
}

int hyleon_execute_setup(hyleon_handle* handle, const char* sql, char** err) {
  const std::shared_ptr<HandleControl> control = AcquireHandle(handle);
  hyleon_handle_state* const state = control != nullptr ? control->state.get() : nullptr;
  return AbiBoundary<int>("hyleon_execute_setup", state, err, 1, [&]() -> int {
    ClearPointer(err);
    if (handle == nullptr || sql == nullptr) {
      RecordError(state, err, "hyleon_execute_setup: handle and sql are required");
      return 1;
    }
    if (control == nullptr || state == nullptr) {
      RecordError(nullptr, err, "hyleon_execute_setup: the connection is closed");
      return 1;
    }
    std::lock_guard<std::mutex> const lock(state->mutex);
    if (state->closed.load(std::memory_order_acquire)) {
      RecordError(state, err, "hyleon_execute_setup: the connection is closed");
      return 1;
    }
    duckdb::ClientContext* const context = ContextOf(control.get());
    if (context == nullptr) {
      RecordError(state, err, "hyleon_execute_setup: the connection has no context");
      return 1;
    }
    AdminGuard const guard(*context);
    QueryResultGuard result;
    if (duckdb_query(control->connection, sql, result.Get()) == DuckDBError) {
      const char* const text = duckdb_result_error(result.Get());
      RecordError(state, err, ::hyleon::c_api::OperationErrorText("hyleon_execute_setup", text));
      return 1;
    }
    RecordSuccess(state);
    return 0;
  });
}

int hyleon_query_begin_setup(hyleon_handle* handle, const char* sql, hyleon_result** out,
                             char** err) {
  const std::shared_ptr<HandleControl> control = AcquireHandle(handle);
  hyleon_handle_state* const state = control != nullptr ? control->state.get() : nullptr;
  return AbiBoundary<int>("hyleon_query_begin_setup", state, err, 1, [&]() -> int {
    ClearPointer(err);
    ClearPointer(out);
    if (handle == nullptr || sql == nullptr || out == nullptr) {
      RecordError(state, err, "hyleon_query_begin_setup: handle, sql and out are required");
      return 1;
    }
    if (control == nullptr) {
      RecordError(nullptr, err, "hyleon_query_begin_setup: the connection is closed");
      return 1;
    }
    PendingResult result(control->state);
    std::lock_guard<std::mutex> const lock(state->mutex);
    if (state->closed.load(std::memory_order_acquire)) {
      RecordError(state, err, "hyleon_query_begin_setup: the connection is closed");
      return 1;
    }
    duckdb::ClientContext* const context = ContextOf(control.get());
    if (context == nullptr) {
      RecordError(state, err, "hyleon_query_begin_setup: the connection has no context");
      return 1;
    }
    AdminGuard const guard(*context);
    if (duckdb_query(control->connection, sql, &result.Get()->result) == DuckDBError) {
      const char* const text = duckdb_result_error(&result.Get()->result);
      RecordError(state, err,
                  ::hyleon::c_api::OperationErrorText("hyleon_query_begin_setup", text));
      return 1;
    }
    RecordSuccess(state);
    *out = result.Release();
    return 0;
  });
}

const char* hyleon_version(void) {
  return GuardAbiQuiet<const char*>(nullptr, [&]() -> const char* {
    static std::once_flag once;
    static std::string version;
    std::call_once(once, [] {
      const char* const engine = duckdb_library_version();
      version = std::string("hyleon/") + HYLEON_SDK_VERSION + " duckdb/" +
                (engine != nullptr ? engine : "unknown");
    });
    return version.c_str();
  });
}

const char* hyleon_last_error(hyleon_handle* handle) {
  return GuardAbiQuiet<const char*>("", [&]() -> const char* {
    const std::shared_ptr<HandleControl> control = AcquireHandle(handle);
    if (control == nullptr) {
      if (handle == nullptr) {
        return "";
      }
      return "the connection is closed";
    }
    if (handle == nullptr) {
      return "";
    }
    return control->state->last_error.c_str();
  });
}

void hyleon_string_free(char* text) {
  GuardAbiVoid([&]() { std::free(text); });
}
}
// NOLINTEND(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc, cppcoreguidelines-pro-bounds-pointer-arithmetic)
