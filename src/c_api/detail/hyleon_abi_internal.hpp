#pragma once

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "detail/embedding_internal.hpp"
#include "duckdb.h"
#include "duckdb.hpp"
#include "hyleon/hyleon.h"
#include "hyleon/pgwire/session_identity.hpp"

// NOLINTBEGIN(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc, cppcoreguidelines-pro-type-reinterpret-cast, bugprone-empty-catch)
struct hyleon_handle_state {
  duckdb_arrow_options arrow_options = nullptr;
  std::string last_error;
  std::mutex mutex;
  std::atomic<bool> closed{false};

  hyleon_handle_state() = default;
  hyleon_handle_state(const hyleon_handle_state&) = delete;
  hyleon_handle_state& operator=(const hyleon_handle_state&) = delete;
  hyleon_handle_state(hyleon_handle_state&&) = delete;
  hyleon_handle_state& operator=(hyleon_handle_state&&) = delete;
  ~hyleon_handle_state() {
    if (arrow_options != nullptr) {
      duckdb_destroy_arrow_options(&arrow_options);
    }
  }
};

struct HandleControl {
  duckdb_database database = nullptr;
  duckdb_connection connection = nullptr;
  std::shared_ptr<hyleon_handle_state> state = std::make_shared<hyleon_handle_state>();

  HandleControl() = default;
  HandleControl(const HandleControl&) = delete;
  HandleControl& operator=(const HandleControl&) = delete;
  HandleControl(HandleControl&&) = delete;
  HandleControl& operator=(HandleControl&&) = delete;
  ~HandleControl() {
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
  bool emitted_batch = false;
};

struct hyleon_prepared {
  std::shared_ptr<hyleon_handle_state> state;
  std::shared_ptr<HandleControl> control;
  duckdb_prepared_statement statement = nullptr;
  bool truncate_statement = false;
};

namespace hyleon::c_api {

inline std::mutex& HandleRegistryMutex() {
  static std::mutex mutex;
  return mutex;
}

inline std::unordered_map<hyleon_handle*, std::shared_ptr<HandleControl>>& HandleRegistry() {
  static std::unordered_map<hyleon_handle*, std::shared_ptr<HandleControl>> registry;
  return registry;
}

inline std::shared_ptr<HandleControl> AcquireHandle(hyleon_handle* handle) {
  if (handle == nullptr) {
    return {};
  }
  std::lock_guard<std::mutex> const lock(HandleRegistryMutex());
  auto& registry = HandleRegistry();
  const auto found = registry.find(handle);
  return found == registry.end() ? std::shared_ptr<HandleControl>{} : found->second;
}

inline hyleon_handle* RegisterHandle(std::shared_ptr<HandleControl> control) {
  static std::atomic<std::uint64_t> next_token{1};
  const std::uint64_t token = next_token.fetch_add(1, std::memory_order_relaxed);
  hyleon_handle* handle = nullptr;
  const auto bits = static_cast<std::uintptr_t>(token << 4U);
  handle = std::bit_cast<hyleon_handle*>(bits);
  std::lock_guard<std::mutex> const lock(HandleRegistryMutex());
  HandleRegistry().emplace(handle, std::move(control));
  return handle;
}

inline std::shared_ptr<HandleControl> UnregisterHandle(hyleon_handle* handle) {
  if (handle == nullptr) {
    return {};
  }
  std::lock_guard<std::mutex> const lock(HandleRegistryMutex());
  auto& registry = HandleRegistry();
  const auto found = registry.find(handle);
  if (found == registry.end()) {
    return {};
  }
  std::shared_ptr<HandleControl> control = std::move(found->second);
  registry.erase(found);
  return control;
}

inline char* CopyString(const std::string& text) {
  auto* out = static_cast<char*>(std::malloc(text.size() + 1));
  if (out == nullptr) {
    return nullptr;
  }
  std::memcpy(out, text.c_str(), text.size() + 1);
  return out;
}

inline void RecordError(hyleon_handle_state* state, char** err, const std::string& message) {
  if (state != nullptr) {
    state->last_error = message;
  }
  if (err != nullptr) {
    *err = CopyString(message);
  }
}

inline void RecordSuccess(hyleon_handle_state* state) {
  if (state != nullptr) {
    state->last_error.clear();
  }
}

inline void RecordSuccessWithSlot(hyleon_handle_state* state, char** err) {
  RecordSuccess(state);
  if (err != nullptr) {
    *err = nullptr;
  }
}

template <class BODY>
void GuardAbiVoid(BODY&& body) {
  try {
    std::forward<BODY>(body)();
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
  return ::hyleon::c_api::AbiBoundary(
      operation, [&](const std::string& message) { RecordError(state, err, message); }, failure,
      std::forward<BODY>(body));
}

template <class FALLBACK, class BODY>
auto GuardAbiQuiet(FALLBACK failure, BODY&& body) -> decltype(body()) {
  try {
    return std::forward<BODY>(body)();
  } catch (...) {
    return failure;
  }
}

inline std::string TakeErrorMessage(duckdb_error_data error_data) {
  std::string message;
  if (duckdb_error_data_has_error(error_data)) {
    const char* const text = duckdb_error_data_message(error_data);
    if (text != nullptr) {
      message = text;
    }
  }
  duckdb_destroy_error_data(&error_data);
  return message;
}

inline void DestroyDataChunk(duckdb_data_chunk* chunk) {
  duckdb_destroy_data_chunk(chunk);
}

class PendingResult {
public:
  explicit PendingResult(std::shared_ptr<hyleon_handle_state> state)
      : result_(new hyleon_result()) {
    result_->state = std::move(state);
  }
  PendingResult(const PendingResult&) = delete;
  PendingResult& operator=(const PendingResult&) = delete;
  PendingResult(PendingResult&&) = delete;
  PendingResult& operator=(PendingResult&&) = delete;
  ~PendingResult() {
    if (result_ != nullptr) {
      duckdb_destroy_result(&result_->result);
      delete result_;
    }
  }

  [[nodiscard]] hyleon_result* Get() const {
    return result_;
  }
  [[nodiscard]] hyleon_result* Release() {
    hyleon_result* const result = result_;
    result_ = nullptr;
    return result;
  }

private:
  hyleon_result* result_ = nullptr;
};

class QueryResultGuard {
public:
  QueryResultGuard() = default;
  QueryResultGuard(const QueryResultGuard&) = delete;
  QueryResultGuard& operator=(const QueryResultGuard&) = delete;
  QueryResultGuard(QueryResultGuard&&) = delete;
  QueryResultGuard& operator=(QueryResultGuard&&) = delete;
  ~QueryResultGuard() {
    duckdb_destroy_result(&result_);
  }

  [[nodiscard]] duckdb_result* Get() {
    return &result_;
  }

private:
  duckdb_result result_ = {};
};

inline int RecordBindState(hyleon_handle_state* state, duckdb_state status, const char* operation,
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

inline int RefuseBind(hyleon_handle_state* state, const char* operation,
                      const std::string& reason) {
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
        std::lock_guard<std::mutex> const lock(state->mutex);
        if (state->closed.load(std::memory_order_acquire)) {
          return RefuseBind(state, operation, "the connection is closed");
        }
        const BindOutcome outcome = std::forward<BIND>(bind)(state, prepared->statement, index);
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

inline bool ApplyConfigOption(duckdb_config config, const char* name, const char* value,
                              char** err) {
  if (duckdb_set_config(config, name, value) != DuckDBError) {
    return true;
  }
  RecordError(nullptr, err,
              std::string("hyleon_open: could not set ") + name + " to \"" + value + "\"");
  return false;
}

inline duckdb::Connection* ConnectionOf(const HandleControl* control) {
  return control != nullptr ? reinterpret_cast<duckdb::Connection*>(control->connection) : nullptr;
}

inline duckdb::ClientContext* ContextOf(const HandleControl* control) {
  duckdb::Connection* const connection = ConnectionOf(control);
  return connection != nullptr && connection->context != nullptr ? connection->context.get()
                                                                 : nullptr;
}

class AdminGuard {
public:
  explicit AdminGuard(duckdb::ClientContext& context)
      : identity_(::hyleon::pgwire::FindSessionIdentity(context)) {
    if (identity_ != nullptr) {
      previous_admin_ = identity_->admin;
      identity_->admin = true;
    }
  }

  AdminGuard(const AdminGuard&) = delete;
  AdminGuard& operator=(const AdminGuard&) = delete;
  AdminGuard(AdminGuard&&) = delete;
  AdminGuard& operator=(AdminGuard&&) = delete;

  ~AdminGuard() {
    if (identity_ != nullptr) {
      identity_->admin = previous_admin_;
    }
  }

private:
  ::hyleon::pgwire::SessionIdentity* identity_ = nullptr;
  bool previous_admin_ = false;
};

inline bool IsAuthenticated(const HandleControl* control) {
  duckdb::ClientContext* const context = ContextOf(control);
  if (context == nullptr) {
    return false;
  }
  const ::hyleon::pgwire::SessionIdentity* const identity =
      ::hyleon::pgwire::FindSessionIdentity(*context);
  return identity != nullptr && identity->authenticated;
}

}
// NOLINTEND(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc, cppcoreguidelines-pro-type-reinterpret-cast, bugprone-empty-catch)
