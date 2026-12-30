#pragma once

#include <span>
#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/exception.hpp"

#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;

namespace duckdb::hyleon::storage::lance::transaction {

struct LanceWriterFormatOptions {
  const char* data_storage_version = nullptr;
  bool normalize_vectors = false;
  bool uncommitted = false;
};

struct LanceWriterLimits {
  uint64_t max_rows_per_file = kLanceDefaultMaxRowsPerFile;
  uint64_t max_rows_per_group = kLanceDefaultMaxRowsPerGroup;
  uint64_t max_bytes_per_file = kLanceDefaultMaxBytesPerFile;
};

class LanceWriterSink {
public:
  LanceWriterSink(vector<string> column_names_p, vector<LogicalType> column_types_p)
      : column_names(std::move(column_names_p)), column_types(std::move(column_types_p)) {}

  LanceWriterSink(const LanceWriterSink&) = delete;
  LanceWriterSink& operator=(const LanceWriterSink&) = delete;
  LanceWriterSink(LanceWriterSink&&) = delete;
  LanceWriterSink& operator=(LanceWriterSink&&) = delete;

  ~LanceWriterSink() {
    Close();
  }

  [[nodiscard]] const vector<string>& ColumnNames() const {
    return column_names;
  }
  [[nodiscard]] const vector<LogicalType>& ColumnTypes() const {
    return column_types;
  }

  ArrowSchema& Schema() {
    return schema_root.arrow_schema;
  }

  void BuildSchema(ClientContext& context) {
    auto props = LanceStorageClientProperties(context.GetClientProperties());
    ArrowConverter::ToArrowSchema(&schema_root.arrow_schema, column_types, column_names, props);
  }

  void Open(ClientContext& context, const string& path, const char* mode,
            const vector<string>& option_keys, const vector<string>& option_values,
            const LanceWriterFormatOptions& format, const LanceWriterLimits& limits) {
    LanceStorageOptionPointers option_pointers(option_keys, option_values);
    auto* session = LanceGetSessionHandle(context);
    if (format.uncommitted) {
      writer = lance_open_uncommitted_writer_with_storage_options(
          path.c_str(), mode, option_pointers.Keys(), option_pointers.Values(),
          option_pointers.Count(), limits.max_rows_per_file, limits.max_rows_per_group,
          limits.max_bytes_per_file, format.data_storage_version, format.normalize_vectors, session,
          &schema_root.arrow_schema);
    } else {
      writer = lance_open_writer_with_storage_options(
          path.c_str(), mode, option_pointers.Keys(), option_pointers.Values(),
          option_pointers.Count(), limits.max_rows_per_file, limits.max_rows_per_group,
          limits.max_bytes_per_file, format.data_storage_version, format.normalize_vectors, session,
          &schema_root.arrow_schema);
    }
    if (writer == nullptr) {
      throw IOException("Failed to open Lance writer: " + path + LanceFormatErrorSuffix());
    }
  }

  void Write(ClientContext& context, DataChunk& chunk) {
    auto array = LanceChunkToArrowArray(context, chunk, column_types);
    if (schema_root.arrow_schema.children != nullptr && array.get()->children != nullptr) {
      const std::span<ArrowSchema*> schema_children(schema_root.arrow_schema.children,
                                                    column_types.size());
      const std::span<ArrowArray*> arrow_children(array.get()->children, column_types.size());
      for (idx_t column = 0; column < column_types.size(); column++) {
        auto* child = schema_children[column];
        if (child == nullptr || (static_cast<uint64_t>(child->flags) & ARROW_FLAG_NULLABLE) != 0) {
          continue;
        }
        auto* arrow_child = arrow_children[column];
        if (arrow_child != nullptr && arrow_child->null_count > 0) {
          throw IOException("Column '%s' is marked non-null but contains null values",
                            column_names[column]);
        }
      }
    }
    auto rc = lance_writer_write_batch(writer, array.get());
    if (rc != 0) {
      throw IOException("Failed to write to Lance dataset" + LanceFormatErrorSuffix());
    }
    row_count += chunk.size();
  }

  int32_t Finish() {
    auto rc = lance_writer_finish(writer);
    writer = nullptr;
    return rc;
  }

  int32_t FinishUncommitted(void** out_transaction) {
    auto rc = lance_writer_finish_uncommitted(writer, out_transaction);
    writer = nullptr;
    return rc;
  }

  void Close() {
    if (writer != nullptr) {
      lance_close_writer(writer);
      writer = nullptr;
    }
  }

  [[nodiscard]] bool IsOpen() const {
    return writer != nullptr;
  }

  [[nodiscard]] idx_t RowCount() const {
    return row_count;
  }

private:
  vector<string> column_names;
  vector<LogicalType> column_types;
  OwnedArrowSchema schema_root;
  void* writer = nullptr;
  idx_t row_count = 0;
};

}
