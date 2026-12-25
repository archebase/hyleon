#include "hyleon/hyleon.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "hyleon_internal.hpp"

namespace {

int& Failures() {
  static int failures = 0;
  return failures;
}

void Expect(bool condition, const char* what) {
  if (condition) {
    std::printf("ok   %s\n", what);
    return;
  }
  std::printf("FAIL %s\n", what);
  Failures()++;
}

bool StartsWithOperation(const char* error, std::string_view operation) {
  if (error == nullptr) {
    return false;
  }
  const std::string prefix = std::string(operation) + ": ";
  return std::strncmp(error, prefix.c_str(), prefix.size()) == 0 &&
         std::strlen(error) > prefix.size();
}

void ReleaseBatch(struct ArrowSchema* schema, struct ArrowArray* array) {
  schema->release(schema);
  array->release(array);
  const std::unique_ptr<ArrowSchema> schema_owner(schema);
  const std::unique_ptr<ArrowArray> array_owner(array);
}

const void* BufferAt(const ArrowArray* array, size_t column, size_t buffer) {
  const std::span<ArrowArray*> children(array->children, static_cast<size_t>(array->n_children));
  const auto& child = *children[column];
  const std::span<const void*> buffers(child.buffers, static_cast<size_t>(child.n_buffers));
  return buffers[buffer];
}

std::int32_t Int32At(const ArrowArray* array, size_t column) {
  std::int32_t value = 0;
  std::memcpy(&value, BufferAt(array, column, 1), sizeof(value));
  return value;
}

std::int64_t Int64At(const ArrowArray* array, size_t column) {
  std::int64_t value = 0;
  std::memcpy(&value, BufferAt(array, column, 1), sizeof(value));
  return value;
}

}

void RunResultChecks(hyleon_handle* handle) {
  char* error = nullptr;
  hyleon_result* result = nullptr;
  Expect(hyleon_query_begin(handle, "SELECT 42 AS answer, 'x' AS label", &result, &error) == 0,
         "query_begin");
  struct ArrowSchema* schema = nullptr;
  struct ArrowArray* array = nullptr;
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 1, "next_batch");
  Expect(array->length == 1, "batch length is 1");
  Expect(array->n_children == 2, "batch has 2 columns");
  const std::span<ArrowSchema*> children(schema->children, schema->n_children);
  Expect(std::strcmp(children[0]->name, "answer") == 0, "column 0 is answer");
  Expect(Int32At(array, 0) == 42, "value 42");
  ReleaseBatch(schema, array);
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 0, "end of data");
  hyleon_result_destroy(result);
}

void RunPreparedChecks(hyleon_handle* handle, hyleon_result*& result, ArrowSchema*& schema,
                       ArrowArray*& array) {
  char* error = nullptr;
  hyleon_prepared* prepared = nullptr;
  Expect(hyleon_prepare(handle, "SELECT ?::INTEGER + ?::INTEGER AS total", &prepared, &error) == 0,
         "prepare arithmetic");
  Expect(hyleon_bind_int64(prepared, 1, 20) == 0, "bind 20");
  Expect(hyleon_bind_int64(prepared, 2, 22) == 0, "bind 22");
  Expect(hyleon_execute_prepared(prepared, &result, &error) == 0, "execute prepared");
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 1, "prepared batch");
  Expect(Int32At(array, 0) == 42, "20 + 22 == 42");
  ReleaseBatch(schema, array);
  hyleon_result_destroy(result);
  Expect(hyleon_bind_int64(prepared, 2, 30) == 0, "rebind 30");
  Expect(hyleon_execute_prepared(prepared, &result, &error) == 0, "re-execute prepared");
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 1, "rebound batch");
  Expect(Int32At(array, 0) == 50, "20 + 30 == 50");
  ReleaseBatch(schema, array);
  hyleon_result_destroy(result);
  hyleon_prepared_destroy(prepared);
}

void RunInsertChecks(hyleon_handle* handle) {
  char* error = nullptr;
  hyleon_result* result = nullptr;
  struct ArrowSchema* schema = nullptr;
  struct ArrowArray* array = nullptr;
  Expect(hyleon_execute(handle, "CREATE TABLE t (k BIGINT, s VARCHAR, b BLOB)", &error) == 0,
         "create table");
  hyleon_prepared* insert = nullptr;
  Expect(hyleon_prepare(handle, "INSERT INTO t VALUES (?, ?, ?)", &insert, &error) == 0,
         "prepare insert");
  const std::array<unsigned char, 3> payload{0x00, 0xff, 0x10};
  Expect(hyleon_bind_int64(insert, 1, 7) == 0, "bind k");
  Expect(hyleon_bind_varchar(insert, 2, "hello") == 0, "bind varchar");
  Expect(hyleon_bind_blob(insert, 3, payload.data(), payload.size()) == 0, "bind blob");
  Expect(hyleon_execute_prepared(insert, &result, &error) == 0, "insert row 1");
  hyleon_result_destroy(result);
  Expect(hyleon_bind_int64(insert, 1, 8) == 0, "rebind k");
  Expect(hyleon_bind_null(insert, 2) == 0, "bind null varchar");
  Expect(hyleon_bind_null(insert, 3) == 0, "bind null blob");
  Expect(hyleon_execute_prepared(insert, &result, &error) == 0, "insert row 2");
  hyleon_result_destroy(result);
  hyleon_prepared_destroy(insert);

  Expect(hyleon_query_begin(handle,
                            "SELECT count(*) AS n, count(b) AS blobs, "
                            "sum(octet_length(b)) AS bytes FROM t",
                            &result, &error) == 0,
         "query summary");
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 1, "summary batch");
  Expect(Int64At(array, 0) == 2, "two rows");
  Expect(Int64At(array, 1) == 1, "one blob");
  Expect(Int64At(array, 2) == 3, "blob is 3 bytes");
  ReleaseBatch(schema, array);
  hyleon_result_destroy(result);
}

void RunErrorChecks(hyleon_handle* handle) {
  char* error = nullptr;
  hyleon_result* result = nullptr;
  hyleon_prepared* prepared = nullptr;
  error = nullptr;
  Expect(hyleon_execute(handle, "SELEC broken", &error) == 1, "broken SQL returns error");
  Expect(error != nullptr && std::strlen(error) > 0, "error message is set");
  Expect(StartsWithOperation(error, "hyleon_execute"), "execute error names the operation");
  Expect(error != nullptr && std::strcmp(hyleon_last_error(handle), error) == 0,
         "last_error matches");
  hyleon_string_free(error);

  Expect(hyleon::detail::OperationErrorText("hyleon_execute", nullptr) ==
             "hyleon_execute: unknown error",
         "a missing engine error text reads as unknown error");
  Expect(hyleon::detail::OperationErrorText("hyleon_execute", "syntax error") ==
             "hyleon_execute: syntax error",
         "engine error text follows the operation prefix");

  std::string caught;
  auto record = [&](const std::string& message) { caught = message; };
  Expect(hyleon::detail::AbiBoundary<int>("hyleon_execute", record, 1,
                                          []() -> int { throw std::bad_alloc(); }) == 1,
         "an out of memory exception returns the failure code");
  Expect(caught == "hyleon_execute: out of memory",
         "an out of memory exception names the operation");
  Expect(
      hyleon::detail::AbiBoundary<int>("hyleon_prepare", record, 1,
                                       []() -> int { throw std::logic_error("the detail"); }) == 1,
      "a standard exception returns the failure code");
  Expect(caught == "hyleon_prepare: the detail",
         "a standard exception names the operation and keeps the detail");
  Expect(hyleon::detail::AbiBoundary<int>("hyleon_bind_blob", record, 1,
                                          []() -> int { throw 42; }) == 1,
         "an unknown exception returns the failure code");
  Expect(caught == "hyleon_bind_blob: the operation failed without a reason",
         "an unknown exception names the operation");
  caught.clear();
  Expect(hyleon::detail::AbiBoundary<int>("hyleon_open", record, 7, []() -> int { return 3; }) == 3,
         "a body that does not throw keeps its return value");
  Expect(caught.empty(), "a body that does not throw records no error");

  error = nullptr;
  Expect(hyleon_query_begin(handle, "SELEC broken", &result, &error) == 1,
         "query_begin with broken SQL returns error");
  Expect(StartsWithOperation(error, "hyleon_query_begin"), "query_begin error names the operation");
  hyleon_string_free(error);
  error = nullptr;

  Expect(hyleon_prepare(handle, "SELEC broken", &prepared, &error) == 1,
         "prepare with broken SQL returns error");
  Expect(StartsWithOperation(error, "hyleon_prepare"), "prepare error names the operation");
  hyleon_string_free(error);
  error = nullptr;
}

void RunArgumentChecks(hyleon_handle* handle) {
  char* error = nullptr;
  hyleon_result* result = nullptr;
  hyleon_prepared* prepared = nullptr;
  struct ArrowSchema* schema = nullptr;
  struct ArrowArray* array = nullptr;

  Expect(hyleon_prepare(handle, "SELECT ?::VARCHAR AS s, ?::BLOB AS b, octet_length(?::BLOB) AS n",
                        &prepared, &error) == 0,
         "prepare the NULL argument statement");
  Expect(hyleon_execute(handle, "SELEC stale", &error) == 1, "a failed execute leaves a message");
  Expect(StartsWithOperation(error, "hyleon_execute"), "the stale message names its own operation");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_bind_varchar(prepared, 1, nullptr) == 1,
         "a varchar bind refuses a NULL value pointer");
  Expect(std::strcmp(hyleon_last_error(handle), "hyleon_bind_varchar: value is required") == 0,
         "the refused varchar bind replaces the stale message with its own");
  Expect(hyleon_bind_blob(prepared, 2, nullptr, 3) == 1,
         "a blob bind refuses a NULL data pointer with a non-zero length");
  Expect(std::strcmp(hyleon_last_error(handle),
                     "hyleon_bind_blob: data is required for a blob of 3 "
                     "bytes") == 0,
         "the refused blob bind names the operation and the length it was given");
  Expect(hyleon_bind_blob(prepared, 2, nullptr, 0) == 0,
         "a blob bind accepts a NULL pointer for an empty blob");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a successful bind clears the message a refused bind recorded");
  Expect(hyleon_bind_varchar(prepared, 1, "x") == 0, "bind the varchar after the refusals");
  Expect(hyleon_bind_blob(prepared, 3, nullptr, 0) == 0, "bind the empty blob");
  Expect(hyleon_execute_prepared(prepared, &result, &error) == 0,
         "execute the statement with an empty blob");
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 1, "empty blob batch");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a successful batch clears the message a failed call recorded");
  Expect(Int64At(array, 2) == 0, "the empty blob is 0 bytes");
  ReleaseBatch(schema, array);
  Expect(hyleon_result_next_batch(result, &schema, &array, &error) == 0,
         "the stream ends after the only batch");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a finished stream leaves no message behind");
  hyleon_result_destroy(result);
  hyleon_prepared_destroy(prepared);

  error = nullptr;
  Expect(hyleon_execute(handle, "CREATE TABLE cleared_eq (k INTEGER)", &error) == 0,
         "execute succeeds before the error check");
  Expect(hyleon_execute(handle, "SELEC cleared_eq", &error) == 1, "execute fails on broken SQL");
  Expect(StartsWithOperation(hyleon_last_error(handle), "hyleon_execute"),
         "a failed execute records its message");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_execute(handle, "DROP TABLE cleared_eq", &error) == 0,
         "execute succeeds after the failure");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a successful execute clears the message the failure recorded");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_query_begin(handle, "SELECT 1 AS a", &result, &error) == 0,
         "query_begin succeeds after the failure");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a successful query_begin clears the message the failure recorded");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_execute(handle, "SELEC cleared_again", &error) == 1,
         "execute fails again on broken SQL");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_prepare(handle, "SELECT ?::INTEGER AS a", &prepared, &error) == 0,
         "prepare succeeds after the failure");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a successful prepare clears the message the failure recorded");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_bind_int64(prepared, 2, 1) == 1,
         "a bind of an index the statement does not have is refused");
  Expect(StartsWithOperation(hyleon_last_error(handle), "hyleon_bind_int64"),
         "an out of range bind names the operation");
  Expect(hyleon_bind_int64(prepared, 1, 7) == 0,
         "a bind of the parameter the statement has succeeds");
  Expect(std::strcmp(hyleon_last_error(handle), "") == 0,
         "a successful bind after an out of range bind clears its message");
  hyleon_prepared_destroy(prepared);
  hyleon_result_destroy(result);
}

void RunKeyChecks(hyleon_handle* handle) {
  char* error = nullptr;
  hyleon_result* result = nullptr;
  hyleon_prepared* prepared = nullptr;
  Expect(hyleon_execute(handle, "CREATE TABLE unique_t (k BIGINT PRIMARY KEY)", &error) == 0,
         "create a table with a primary key");
  Expect(hyleon_prepare(handle, "INSERT INTO unique_t VALUES (?)", &prepared, &error) == 0,
         "prepare an insert into the keyed table");
  Expect(hyleon_bind_int64(prepared, 1, 1) == 0, "bind the first key");
  Expect(hyleon_execute_prepared(prepared, &result, &error) == 0, "insert the first row");
  hyleon_result_destroy(result);
  Expect(hyleon_bind_int64(prepared, 1, 1) == 0, "rebind the taken key");
  Expect(hyleon_execute_prepared(prepared, &result, &error) == 1,
         "a duplicate key fails when the statement runs");
  Expect(StartsWithOperation(error, "hyleon_execute_prepared"),
         "execute_prepared error names the operation");
  hyleon_string_free(error);
  error = nullptr;
  hyleon_prepared_destroy(prepared);

  error = nullptr;
  Expect(hyleon_query_begin(handle, "SELECT [1, 2] AS ragged, [3] AS other", &result, &error) == 0,
         "query_begin for the batch failure case");
  if (result != nullptr) {
    struct ArrowSchema* bad_schema = nullptr;
    struct ArrowArray* bad_array = nullptr;
    const int batch = hyleon_result_next_batch(result, &bad_schema, &bad_array, &error);
    Expect(batch == 1 || batch == 0, "a ragged array is either converted or refused");
    if (batch == 1) {
      ReleaseBatch(bad_schema, bad_array);
    } else {
      Expect(bad_schema == nullptr && bad_array == nullptr,
             "a refused batch hands back no half-built structs");
      hyleon_string_free(error);
      error = nullptr;
    }
    hyleon_result_destroy(result);
  }

  for (const char* const statement : {"SELEC 1", "SELECT * FROM no_such_table", "SELECT 1/0"}) {
    error = nullptr;
    const int rc = hyleon_execute(handle, statement, &error);
    Expect(rc == 1 || rc == 0, "a bad statement returns a code, never throws");
    hyleon_string_free(error);
  }

  Expect(hyleon_prepare(handle, "SELEC broken", &prepared, nullptr) == 1,
         "a failed prepare with no error slot still returns an error code");
  Expect(hyleon_query_begin(handle, "SELEC broken", &result, nullptr) == 1,
         "a failed query_begin with no error slot still returns an error code");
  Expect(hyleon_execute(handle, "SELEC broken", nullptr) == 1,
         "a failed execute with no error slot still returns an error code");
  Expect(hyleon_prepare(handle, "SELECT ?::INTEGER AS a", nullptr, &error) == 1,
         "prepare refuses a NULL out pointer");
  Expect(error != nullptr && std::strlen(error) > 0, "prepare sets the out pointer error");
  hyleon_string_free(error);
  error = nullptr;
}

void RunOpenFailureChecks(hyleon_handle* handle) {
  char* error = nullptr;
  error = nullptr;
  hyleon_handle* const unwritable =
      hyleon_open("/proc/hyleon-cannot-open-here/db", 1, nullptr, nullptr, &error);
  Expect(unwritable == nullptr, "hyleon_open refuses an unusable path");
  Expect(error != nullptr && std::strlen(error) > 0, "hyleon_open sets an error message");
  hyleon_string_free(error);

  error = nullptr;
  hyleon_handle* const bad_limit = hyleon_open(nullptr, 1, "bogus-limit", nullptr, &error);
  Expect(bad_limit == nullptr, "hyleon_open refuses a memory_limit it cannot apply");
  Expect(error != nullptr && std::strstr(error, "memory_limit") != nullptr,
         "a refused memory_limit names the option");
  Expect(bad_limit == nullptr || error != nullptr,
         "a refused memory_limit leaves an error message");
  hyleon_string_free(error);
  error = nullptr;

  hyleon_handle* const limited = hyleon_open(nullptr, 1, "512MB", nullptr, &error);
  Expect(limited != nullptr, "hyleon_open applies a valid memory_limit");
  if (limited != nullptr) {
    hyleon_result* limit_result = nullptr;
    const bool queried =
        hyleon_query_begin(limited, "SELECT current_setting('memory_limit') AS limit",
                           &limit_result, &error) == 0;
    Expect(queried, "query the applied memory_limit");
    if (queried) {
      struct ArrowSchema* limit_schema = nullptr;
      struct ArrowArray* limit_array = nullptr;
      const bool read =
          hyleon_result_next_batch(limit_result, &limit_schema, &limit_array, &error) == 1;
      Expect(read, "read the applied memory_limit");
      if (read) {
        const auto offsets = std::span<const std::int32_t>(
            static_cast<const std::int32_t*>(BufferAt(limit_array, 0, 1)), 2);
        const auto data = std::span<const char>(
            static_cast<const char*>(BufferAt(limit_array, 0, 2)), static_cast<size_t>(offsets[1]));
        const auto slice = data.subspan(static_cast<size_t>(offsets[0]),
                                        static_cast<size_t>(offsets[1] - offsets[0]));
        const std::string applied(slice.data(), slice.size());
        Expect(applied == "488.2 MiB", "the applied memory_limit matches 512MB");
        ReleaseBatch(limit_schema, limit_array);
      }
      hyleon_result_destroy(limit_result);
    }
    hyleon_close(limited);
  }
}

void RunChildOutlivingChecks(hyleon_handle* handle) {
  char* error = nullptr;
  error = nullptr;
  hyleon_handle* const closing = hyleon_open(nullptr, 1, "512MB", nullptr, &error);
  Expect(closing != nullptr, "open the handle the children outlive");
  hyleon_result* live_result = nullptr;
  Expect(hyleon_query_begin(closing, "SELECT range AS v FROM range(100000)", &live_result,
                            &error) == 0,
         "begin a result before closing its handle");
  hyleon_prepared* live_prepared = nullptr;
  Expect(hyleon_prepare(closing, "SELECT ?::INTEGER AS a", &live_prepared, &error) == 0,
         "prepare a statement before closing its handle");
  hyleon_close(closing);

  struct ArrowSchema* late_schema = nullptr;
  struct ArrowArray* late_array = nullptr;
  error = nullptr;
  Expect(hyleon_result_next_batch(live_result, &late_schema, &late_array, &error) == -1,
         "a result after its handle closed reports an error instead of reading freed memory");
  Expect(late_schema == nullptr && late_array == nullptr,
         "a refused late batch hands back no partial structs");
  Expect(error != nullptr && std::strstr(error, "closed") != nullptr,
         "a late batch names the closed connection");
  hyleon_string_free(error);
  error = nullptr;
  Expect(hyleon_result_next_batch(live_result, &late_schema, &late_array, &error) == -1,
         "a late batch keeps reporting the closed connection");
  hyleon_string_free(error);
  error = nullptr;

  Expect(hyleon_bind_int64(live_prepared, 1, 42) == 1, "a bind after its handle closed is refused");
  Expect(hyleon_bind_varchar(live_prepared, 1, "x") == 1,
         "a varchar bind after its handle closed is refused");
  hyleon_result* late_result = nullptr;
  Expect(hyleon_execute_prepared(live_prepared, &late_result, &error) == 1,
         "an execute_prepared after its handle closed is refused");
  Expect(late_result == nullptr, "a refused execute_prepared hands back no result");
  Expect(error != nullptr && std::strstr(error, "closed") != nullptr,
         "a late execute_prepared names the closed connection");
  hyleon_string_free(error);
  error = nullptr;
  hyleon_result_destroy(live_result);
  hyleon_prepared_destroy(live_prepared);
}

int main() {
  char* error = nullptr;
  hyleon_handle* const handle = hyleon_open(nullptr, 1, "512MB", nullptr, &error);
  if (handle == nullptr) {
    std::printf("FAIL hyleon_open: %s\n", error != nullptr ? error : "unknown");
    hyleon_string_free(error);
    return 1;
  }
  std::printf("version: %s\n", hyleon_version());
  RunResultChecks(handle);
  hyleon_result* result = nullptr;
  struct ArrowSchema* schema = nullptr;
  struct ArrowArray* array = nullptr;
  RunPreparedChecks(handle, result, schema, array);
  RunInsertChecks(handle);
  RunErrorChecks(handle);
  RunArgumentChecks(handle);
  RunKeyChecks(handle);
  RunOpenFailureChecks(handle);
  hyleon_close(handle);
  RunChildOutlivingChecks(handle);
  std::printf("%d failure(s)\n", Failures());
  return Failures() == 0 ? 0 : 1;
}
