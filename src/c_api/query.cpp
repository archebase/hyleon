#include "hyleon/hyleon.h"

#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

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

int hyleon_execute(hyleon_handle* handle, const char* sql, char** err) {
  const std::shared_ptr<HandleControl> control = AcquireHandle(handle);
  hyleon_handle_state* const state = control != nullptr ? control->state.get() : nullptr;
  return AbiBoundary<int>("hyleon_execute", state, err, 1, [&]() -> int {
    ClearPointer(err);
    if (handle == nullptr || sql == nullptr) {
      RecordError(state, err, "hyleon_execute: handle and sql are required");
      return 1;
    }
    if (control == nullptr || state == nullptr) {
      RecordError(nullptr, err, "hyleon_execute: the connection is closed");
      return 1;
    }
    std::lock_guard<std::mutex> const lock(state->mutex);
    if (state->closed.load(std::memory_order_acquire)) {
      RecordError(state, err, "hyleon_execute: the connection is closed");
      return 1;
    }
    if (!IsAuthenticated(control.get())) {
      RecordError(state, err, "hyleon_execute: authentication is required");
      return 1;
    }
    QueryResultGuard result;
    duckdb::ClientContext* const context = ContextOf(control.get());
    std::optional<::hyleon::pgwire::TruncateStatementScope> truncate_scope;
    if (context != nullptr) {
      truncate_scope.emplace(*context, ::hyleon::pgwire::ResolveTruncateStatement(*context, sql));
    }
    if (duckdb_query(control->connection, sql, result.Get()) == DuckDBError) {
      const char* const text = duckdb_result_error(result.Get());
      RecordError(state, err, ::hyleon::c_api::OperationErrorText("hyleon_execute", text));
      return 1;
    }
    RecordSuccess(state);
    return 0;
  });
}

int hyleon_query_begin(hyleon_handle* handle, const char* sql, hyleon_result** out, char** err) {
  const std::shared_ptr<HandleControl> control = AcquireHandle(handle);
  hyleon_handle_state* const state = control != nullptr ? control->state.get() : nullptr;
  return AbiBoundary<int>("hyleon_query_begin", state, err, 1, [&]() -> int {
    ClearPointer(err);
    ClearPointer(out);
    if (handle == nullptr || sql == nullptr || out == nullptr) {
      RecordError(state, err, "hyleon_query_begin: handle, sql and out are required");
      return 1;
    }
    if (control == nullptr || state == nullptr) {
      RecordError(nullptr, err, "hyleon_query_begin: the connection is closed");
      return 1;
    }
    PendingResult result(control->state);
    std::lock_guard<std::mutex> const lock(state->mutex);
    if (state->closed.load(std::memory_order_acquire)) {
      RecordError(state, err, "hyleon_query_begin: the connection is closed");
      return 1;
    }
    if (!IsAuthenticated(control.get())) {
      RecordError(state, err, "hyleon_query_begin: authentication is required");
      return 1;
    }
    duckdb::ClientContext* const context = ContextOf(control.get());
    std::optional<::hyleon::pgwire::TruncateStatementScope> truncate_scope;
    if (context != nullptr) {
      truncate_scope.emplace(*context, ::hyleon::pgwire::ResolveTruncateStatement(*context, sql));
    }
    if (duckdb_query(control->connection, sql, &result.Get()->result) == DuckDBError) {
      const char* const text = duckdb_result_error(&result.Get()->result);
      RecordError(state, err, ::hyleon::c_api::OperationErrorText("hyleon_query_begin", text));
      return 1;
    }
    RecordSuccess(state);
    *out = result.Release();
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
          const char* const text = duckdb_result_error(&result->result);
          if (text != nullptr) {
            result->finished = true;
            RecordError(state, err,
                        ::hyleon::c_api::OperationErrorText("hyleon_result_next_batch", text));
            return -1;
          }
          const idx_t column_count = duckdb_column_count(&result->result);
          if (result->emitted_batch || column_count == 0) {
            result->finished = true;
            RecordSuccess(state);
            return 0;
          }
          std::vector<duckdb_logical_type> types(column_count);
          for (idx_t column = 0; column < column_count; column++) {
            types[column] = duckdb_column_logical_type(&result->result, column);
          }
          chunk = duckdb_create_data_chunk(types.data(), column_count);
          for (auto& type : types) {
            duckdb_destroy_logical_type(&type);
          }
          if (chunk == nullptr) {
            result->finished = true;
            RecordError(
                state, err,
                "hyleon_result_next_batch: could not build an empty batch for the result schema");
            return -1;
          }
          duckdb_data_chunk_set_size(chunk, 0);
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
              ::hyleon::c_api::OperationErrorText("hyleon_result_next_batch", message.c_str()));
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
              ::hyleon::c_api::OperationErrorText("hyleon_result_next_batch", message.c_str()));
          return -1;
        }

        *out_schema = schema;
        *out_array = array;
        result->emitted_batch = true;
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
}
// NOLINTEND(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc)
