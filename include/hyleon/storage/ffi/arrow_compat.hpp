#pragma once

#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;
class DataChunk;
class Identifier;
struct LogicalType;
}

namespace hyleon::storage {

using duckdb::ArrowArrayWrapper;
using duckdb::ArrowTableSchema;
using duckdb::ClientContext;
using duckdb::DataChunk;
using duckdb::Identifier;
using duckdb::LogicalType;
using duckdb::shared_ptr;
using duckdb::vector;
using std::string;

std::vector<std::string> LanceCoerceArrowBatchColumns(ArrowArrayWrapper& chunk,
                                                      ArrowSchema& schema);

struct OwnedArrowSchema {
  OwnedArrowSchema() = default;
  OwnedArrowSchema(const OwnedArrowSchema&) = delete;
  OwnedArrowSchema& operator=(const OwnedArrowSchema&) = delete;
  OwnedArrowSchema(OwnedArrowSchema&&) = delete;
  OwnedArrowSchema& operator=(OwnedArrowSchema&&) = delete;

  ArrowSchema arrow_schema{};

  ~OwnedArrowSchema() {
    if (arrow_schema.release != nullptr) {
      arrow_schema.release(&arrow_schema);
    }
  }
};

struct OwnedArrowArray {
  OwnedArrowArray() = default;
  OwnedArrowArray(const OwnedArrowArray&) = delete;
  OwnedArrowArray& operator=(const OwnedArrowArray&) = delete;
  OwnedArrowArray(OwnedArrowArray&& other) noexcept;
  OwnedArrowArray& operator=(OwnedArrowArray&& other) noexcept;
  ~OwnedArrowArray();

  ArrowArray* get() {
    return &arrow_array;
  }

  ArrowArray arrow_array{};
};

struct OwnedArrowBatch {
  OwnedArrowSchema schema;
  shared_ptr<ArrowArrayWrapper> chunk;

  std::vector<std::string> CoerceLanceColumns() {
    return LanceCoerceArrowBatchColumns(*chunk, schema.arrow_schema);
  }

  ArrowSchema& Schema() {
    return schema.arrow_schema;
  }
};

OwnedArrowArray LanceChunkToArrowArray(ClientContext& context, DataChunk& chunk,
                                       const vector<LogicalType>& types);

bool LanceNextStreamBatchToArrowChunk(void*& stream, OwnedArrowBatch& out_batch);

enum class LanceStreamNextStatus : uint8_t {
  BATCH,
  END,
  ERROR,
};

struct LanceStreamNextOutcome {
  LanceStreamNextStatus status = LanceStreamNextStatus::ERROR;
  void* batch = nullptr;
  int32_t error_code = 0;
  string error_message;
  string error_raw_message;
  std::vector<void*> trailing_batches;

  [[nodiscard]] bool IsBatch() const {
    return status == LanceStreamNextStatus::BATCH;
  }
  [[nodiscard]] bool IsEnd() const {
    return status == LanceStreamNextStatus::END;
  }
  [[nodiscard]] bool IsError() const {
    return status == LanceStreamNextStatus::ERROR;
  }
};

LanceStreamNextOutcome LanceReadStreamNext(void* stream);
LanceStreamNextOutcome LanceStreamOutcomeOfRawStatus(int32_t rc, void* batch);

string LanceDescribeStreamNextFailure(const LanceStreamNextOutcome& outcome);

struct LanceStreamCreateFailure {
  int32_t code = 0;
  string message;
  string raw_message;
};

struct LanceStreamCreateResult {
  void* stream = nullptr;
  LanceStreamCreateFailure failure;

  [[nodiscard]] bool IsSuccess() const {
    return stream != nullptr;
  }
  [[nodiscard]] bool IsFailure() const {
    return stream == nullptr;
  }
};

LanceStreamCreateResult LanceCreateStreamChecked(void* stream);
LanceStreamCreateResult LanceStreamCreateOutcomeOfRawHandle(
    void* stream, const LanceStreamCreateFailure& failure);

string LanceDescribeStreamCreateFailure(const LanceStreamCreateFailure& failure);
bool LanceIsFilterPushdownUnsupported(const LanceStreamCreateFailure& failure);

string LanceJoinStreamCreateFailures(const LanceStreamCreateFailure& first,
                                     const LanceStreamCreateFailure& second);
LanceStreamCreateFailure LanceCombineStreamCreateFailures(const LanceStreamCreateFailure& first,
                                                          const LanceStreamCreateFailure& second);

string LanceExecStreamCreateMessage(const string& failure);
[[noreturn]] void ThrowLanceExecStreamCreateFailure(const string& failure);

struct LanceFilterFallbackDecision {
  bool retry = false;
  bool count_fallback = false;
};

LanceFilterFallbackDecision LanceDecideFilterFallback(const LanceStreamCreateFailure& failure,
                                                      bool limit_offset_pushed_down,
                                                      bool filter_pushed_down);

std::vector<std::string> LanceCoerceArrowSchemaForDuckDB(ArrowSchema& schema);

struct LanceArrowSchemaOutput {
  ArrowSchema* schema_root = nullptr;
  ArrowTableSchema* arrow_table = nullptr;
  vector<string>* column_names = nullptr;
  vector<LogicalType>* column_types = nullptr;
  bool coerce = true;
  vector<string>* out_coerced_columns = nullptr;
};

void LanceLoadArrowSchema(ClientContext& context, void* schema_handle, const string& schema_label,
                          const string& display_uri, LanceArrowSchemaOutput output,
                          vector<LogicalType>& return_types, vector<Identifier>& names);

}
