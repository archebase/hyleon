#include "hyleon/hyleon.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <atomic>
#include "c_api/detail/embedding_internal.hpp"
#include "detail/hyleon_abi_internal.hpp"
#include "duckdb.h"
#include "duckdb.hpp"
#include "hyleon/pgwire/session_identity.hpp"
// NOLINTBEGIN(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc)
using namespace ::hyleon::c_api;
using namespace ::hyleon::pgwire;

extern "C" {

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
        bool truncate_statement = false;
        {
          std::lock_guard<std::mutex> const lock(state->mutex);
          if (state->closed.load(std::memory_order_acquire)) {
            RecordError(state, err, "hyleon_prepare: the connection is closed");
            return 1;
          }
          if (!IsAuthenticated(handle)) {
            RecordError(state, err, "hyleon_prepare: authentication is required");
            return 1;
          }
          duckdb::ClientContext* const context = ContextOf(handle);
          std::optional<::hyleon::pgwire::TruncateStatementScope> truncate_scope;
          if (context != nullptr) {
            truncate_statement = ::hyleon::pgwire::ResolveTruncateStatement(*context, sql);
            truncate_scope.emplace(*context, truncate_statement);
          }
          if (duckdb_prepare(handle->connection, sql, &statement) == DuckDBError) {
            const char* const text =
                statement != nullptr ? duckdb_prepare_error(statement) : nullptr;
            RecordError(state, err, ::hyleon::c_api::OperationErrorText("hyleon_prepare", text));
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
        prepared->truncate_statement = truncate_statement;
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
        std::lock_guard<std::mutex> const lock(state->mutex);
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
        std::optional<::hyleon::pgwire::TruncateStatementScope> truncate_scope;
        if (context != nullptr) {
          truncate_scope.emplace(*context, prepared->truncate_statement);
        }
        if (duckdb_execute_prepared(prepared->statement, &result->result) == DuckDBError) {
          const char* const text = duckdb_result_error(&result->result);
          RecordError(state, err,
                      ::hyleon::c_api::OperationErrorText("hyleon_execute_prepared", text));
          duckdb_destroy_result(&result->result);
          delete result;
          return 1;
        }
        RecordSuccess(state);
        *out = result;
        return 0;
      });
}
}
// NOLINTEND(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc)
