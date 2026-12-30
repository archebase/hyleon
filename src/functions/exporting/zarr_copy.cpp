#include "duckdb/hyleon/extension/copy_options.hpp"
#include "duckdb/hyleon/functions/exporting/export_copy.hpp"
#include "duckdb/hyleon/functions/exporting/export_query.hpp"

#include "duckdb/hyleon/functions/exporting/export_vectors.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/identifier_char.hpp"
#include "hyleon/common/text/utf8.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/hyleon/functions/exporting/export_registration.hpp"
#include "duckdb/hyleon/media/zstd_codec.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::exporting {

namespace {

struct ZarrBindData : public FunctionData {
  vector<Identifier> names;
  vector<LogicalType> types;
  std::vector<std::string> nodes;
  idx_t chunk_rows = 1024;
  ExportRowOrder order_column;
  std::string compressor;
  int compression_level = 3;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    return make_uniq<ZarrBindData>(*this);
  }

  [[nodiscard]] bool Equals(const FunctionData& other) const override {
    const auto& that = other.Cast<ZarrBindData>();
    return names == that.names && types == that.types && nodes == that.nodes &&
           chunk_rows == that.chunk_rows && order_column == that.order_column &&
           compressor == that.compressor && compression_level == that.compression_level;
  }
};

struct ZarrGlobalState : public GlobalFunctionData {
  std::string path;
  ExportRowBuffer rows;
};

struct ZarrLocalState : public LocalFunctionData {};

std::string NodeName(const std::string& name, idx_t index) {
  bool usable = !name.empty() && name.front() != '.';
  for (const char character : name) {
    usable = usable && (::hyleon::common::text::IsIdentifierChar(character) || character == '-' ||
                        character == '.');
  }
  if (usable) {
    return name;
  }
  std::string sanitized;
  for (const char character : name) {
    sanitized.push_back(::hyleon::common::text::IsIdentifierChar(character) ? character : '_');
  }
  return "column_" + std::to_string(index) + "_" + sanitized;
}

void AppendUtf32(std::string& out, std::string_view text, idx_t width, const std::string& column) {
  idx_t written = 0;
  for (size_t index = 0; index < text.size();) {
    ::hyleon::common::text::Utf8CodePoint decoded;
    if (::hyleon::common::text::ReadUtf8CodePoint(text, index, decoded) !=
        ::hyleon::common::text::Utf8Status::Ok) {
      throw InvalidInputException("COPY FORMAT zarr cannot encode column %s: it is not UTF-8",
                                  column);
    }
    const uint32_t code_point = decoded.code_point;
    WriteLittleEndian(out, code_point, 4);
    written++;
  }
  if (written > width) {
    throw InternalException("COPY FORMAT zarr measured column %s shorter than its values", column);
  }
  while (written < width) {
    WriteLittleEndian(out, 0, 4);
    written++;
  }
}

void AppendScalar(std::string& out, const LogicalType& type, const ExportColumn& column,
                  idx_t row) {
  const bool valid = column.Valid(row);
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
      out.push_back(static_cast<char>(valid && column.Number<bool>(row) ? 1 : 0));
      return;
    case LogicalTypeId::TINYINT:
      WriteLittleEndian(out, static_cast<uint64_t>(valid ? column.Number<int8_t>(row) : 0), 1);
      return;
    case LogicalTypeId::SMALLINT:
      WriteLittleEndian(out, static_cast<uint64_t>(valid ? column.Number<int16_t>(row) : 0), 2);
      return;
    case LogicalTypeId::INTEGER:
      WriteLittleEndian(out, static_cast<uint64_t>(valid ? column.Number<int32_t>(row) : 0), 4);
      return;
    case LogicalTypeId::BIGINT:
      WriteLittleEndian(out, static_cast<uint64_t>(valid ? column.Number<int64_t>(row) : 0), 8);
      return;
    case LogicalTypeId::UTINYINT:
      WriteLittleEndian(out, valid ? column.Number<uint8_t>(row) : 0, 1);
      return;
    case LogicalTypeId::USMALLINT:
      WriteLittleEndian(out, valid ? column.Number<uint16_t>(row) : 0, 2);
      return;
    case LogicalTypeId::UINTEGER:
      WriteLittleEndian(out, valid ? column.Number<uint32_t>(row) : 0, 4);
      return;
    case LogicalTypeId::UBIGINT:
      WriteLittleEndian(out, valid ? column.Number<uint64_t>(row) : 0, 8);
      return;
    case LogicalTypeId::FLOAT:
      WriteF32(out, valid ? column.Number<float>(row) : 0.0F);
      return;
    case LogicalTypeId::DOUBLE:
      WriteF64(out, valid ? column.Number<double>(row) : 0.0);
      return;
    default:
      throw InternalException("COPY FORMAT zarr reached a type it does not write");
  }
}

template <class VISIT>
void ForEachCell(Connection& connection, const std::string& sql, VISIT visit) {
  const auto result =
      QueryOrThrow(connection, sql, "COPY FORMAT zarr could not read its rows back");
  while (true) {
    const auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    auto column = ExportColumn(*chunk, 0);
    visit(column, *chunk);
  }
}

std::string CompressorJson(const ZarrBindData& bind) {
  if (bind.compressor.empty()) {
    return "null";
  }
  return JsonObjectElements(
      {{"id", JsonQuote("zstd")}, {"level", std::to_string(bind.compression_level)}}, true);
}

std::string ZarrayJson(const std::string& dtype, const std::vector<int64_t>& shape,
                       const std::vector<int64_t>& chunks, const std::string& fill_value,
                       const std::string& compressor) {
  return JsonObjectElements({{"chunks", JsonShape(chunks)},
                             {"compressor", compressor},
                             {"dtype", JsonQuote(dtype)},
                             {"fill_value", fill_value},
                             {"filters", "null"},
                             {"order", JsonQuote("C")},
                             {"shape", JsonShape(shape)},
                             {"zarr_format", "2"}},
                            true);
}

idx_t CheckedMultiply(idx_t left, idx_t right, const std::string& name, const char* quantity) {
  idx_t product = 0;
  if (!TryMultiplyOperator::Operation(left, right, product)) {
    throw InvalidInputException(
        "COPY FORMAT zarr cannot size the %s of column %s: %llu times %llu overflows", quantity,
        name, static_cast<uint64_t>(left), static_cast<uint64_t>(right));
  }
  return product;
}

constexpr auto kMaxChunkBytes = static_cast<idx_t>(std::numeric_limits<int32_t>::max());
constexpr auto kMaxChunkRows = static_cast<int64_t>(std::numeric_limits<int32_t>::max());
constexpr auto kCompressionLevels = std::pair<int64_t, int64_t>{kMinZstdLevel, kMaxZstdLevel};
constexpr const char* kZarrChunkContext = "zarr zstd chunk";

struct ZarrColumnPlan {
  idx_t column = 0;
  LogicalType value_type;
  bool list = false;
  std::string dtype;
  std::string fill_value = "0";
  idx_t element_width = 0;
  idx_t list_length = 1;
  idx_t row_width = 0;
  idx_t chunk_rows = 1;
  idx_t chunk_buffer_bytes = 0;
};

ZarrColumnPlan PlanColumn(const ZarrBindData& bind, const ExportColumnProfile& profile,
                          idx_t column) {
  const auto& name = bind.names[column].GetIdentifierName();
  const auto& type = bind.types[column];
  ZarrColumnPlan plan;
  plan.column = column;
  plan.value_type = ValueType(type);
  plan.list = IsListType(type);
  const auto& value_type = plan.value_type;
  plan.element_width = ZarrElementWidth(value_type);
  if (value_type.id() == LogicalTypeId::VARCHAR) {
    const auto width = StringWidthOf(profile, "zarr");
    plan.dtype = "<U" + std::to_string(width);
    plan.element_width = 4 * width;
    plan.fill_value = "null";
  } else {
    plan.dtype = ZarrDType(value_type);
    if (value_type.id() == LogicalTypeId::BOOLEAN) {
      plan.fill_value = "false";
    } else if (value_type.id() == LogicalTypeId::FLOAT ||
               value_type.id() == LogicalTypeId::DOUBLE) {
      plan.fill_value = "0.0";
    }
  }
  if (plan.list) {
    plan.list_length = ListLengthOf(profile, name, "zarr");
  }

  if (!IsSupportedValueType(value_type)) {
    throw InvalidInputException("COPY FORMAT zarr cannot write column %s: the type %s has no array",
                                name, value_type.ToString());
  }

  plan.row_width = CheckedMultiply(plan.element_width, plan.list_length, name, "row width");
  plan.chunk_rows = std::max<idx_t>(1, bind.chunk_rows);
  plan.chunk_buffer_bytes = CheckedMultiply(plan.chunk_rows, plan.row_width, name, "chunk buffer");
  if (plan.chunk_buffer_bytes > kMaxChunkBytes) {
    throw InvalidInputException(
        "COPY FORMAT zarr cannot buffer a chunk of %llu bytes for column %s: lower CHUNK_ROWS",
        static_cast<uint64_t>(plan.chunk_buffer_bytes), name);
  }
  return plan;
}

void AppendListElement(std::string& out, const ZarrColumnPlan& plan, const ExportColumn& column,
                       idx_t row, const std::string& name) {
  if (plan.element_width == 0) {
    throw InternalException("COPY FORMAT zarr reached a string list we did not size");
  }
  if (!column.Valid(row)) {
    AppendUtf32(out, std::string_view(), plan.element_width / 4, name);
    return;
  }
  if (plan.value_type.id() == LogicalTypeId::VARCHAR) {
    const auto text = column.Text(row);
    AppendUtf32(out, std::string_view(text.GetData(), text.GetSize()), plan.element_width / 4,
                name);
    return;
  }
  AppendScalar(out, plan.value_type, column, row);
}

void AppendListCell(std::string& out, const ZarrColumnPlan& plan, const ExportColumn& column,
                    idx_t row, const std::string& name) {
  if (!column.Valid(row)) {
    out.append(plan.row_width, '\0');
    return;
  }
  const auto entry = column.Entry(row);
  for (idx_t index = 0; index < entry.length; index++) {
    AppendListElement(out, plan, column.Child(), entry.offset + index, name);
  }
}

std::string TextBytes(const ExportColumn& column, idx_t row) {
  if (!column.Valid(row)) {
    return {};
  }
  return column.Text(row).GetString();
}

void WriteColumn(FileSystem& fs, const ZarrBindData& bind, const ExportRowBuffer& rows,
                 const ZarrColumnPlan& plan, idx_t total_rows, const std::string& prefix) {
  const auto& name = bind.names[plan.column].GetIdentifierName();
  const auto& value_type = plan.value_type;
  const auto node_path = JoinStoragePath(prefix, bind.nodes[plan.column]);
  EnsureDirectory(fs, node_path);

  std::string chunk_bytes;
  chunk_bytes.reserve(plan.chunk_buffer_bytes);
  idx_t rows_in_chunk = 0;
  int64_t chunk_index = 0;
  auto flush = [&]() {
    if (rows_in_chunk == 0) {
      return;
    }
    const auto chunk_path = JoinStoragePath(
        node_path, plan.list ? std::to_string(chunk_index) + ".0" : std::to_string(chunk_index));
    const auto payload =
        bind.compressor.empty()
            ? chunk_bytes
            : ZstdCompressFrame(chunk_bytes, bind.compression_level, kZarrChunkContext);
    WriteTextFile(fs, chunk_path, payload);
    chunk_bytes.clear();
    rows_in_chunk = 0;
    chunk_index++;
  };
  ForEachCell(rows.GetConnection(),
              rows.OrderedSelect(rows.QuotedColumn(plan.column), bind.order_column),
              [&](ExportColumn& column, DataChunk& chunk) {
                for (idx_t row = 0; row < chunk.size(); row++) {
                  if (plan.list) {
                    AppendListCell(chunk_bytes, plan, column, row, name);
                  } else if (value_type.id() == LogicalTypeId::VARCHAR) {
                    const std::string text = TextBytes(column, row);
                    AppendUtf32(chunk_bytes, text, plan.element_width / 4, name);
                  } else {
                    AppendScalar(chunk_bytes, value_type, column, row);
                  }
                  rows_in_chunk++;
                  if (rows_in_chunk >= plan.chunk_rows) {
                    flush();
                  }
                }
              });
  flush();

  const std::vector<int64_t> shape =
      plan.list ? std::vector<int64_t>{static_cast<int64_t>(total_rows),
                                       static_cast<int64_t>(plan.list_length)}
                : std::vector<int64_t>{static_cast<int64_t>(total_rows)};
  const std::vector<int64_t> chunks =
      plan.list ? std::vector<int64_t>{static_cast<int64_t>(plan.chunk_rows),
                                       static_cast<int64_t>(plan.list_length)}
                : std::vector<int64_t>{static_cast<int64_t>(plan.chunk_rows)};
  WriteTextFile(fs, JoinStoragePath(node_path, ".zarray"),
                ZarrayJson(plan.dtype, shape, chunks, plan.fill_value, CompressorJson(bind)));
  WriteTextFile(fs, JoinStoragePath(node_path, ".zattrs"),
                plan.list ? R"({"_ARRAY_DIMENSIONS": ["frame", "feature"]})"
                          : R"({"_ARRAY_DIMENSIONS": ["frame"]})");
}

std::string GroupAttrsJson(const ZarrBindData& bind, idx_t rows) {
  std::vector<std::string> columns;
  columns.reserve(bind.names.size());
  for (idx_t column = 0; column < bind.names.size(); column++) {
    columns.push_back(
        JsonObjectElements({{"name", JsonQuote(bind.names[column].GetIdentifierName())},
                            {"array", JsonQuote(bind.nodes[column])}},
                           true));
  }
  const std::string hyleon_export =
      JsonObjectElements({{"version", "1"},
                          {"rows", std::to_string(rows)},
                          {"chunk_rows", std::to_string(bind.chunk_rows)}},
                         true);
  return JsonObjectElements(
      {{"hyleon_export", hyleon_export}, {"columns", JsonArrayElements(columns, true)}}, true);
}

const CopyOptionTable& kZarrCopyOptions() {
  static const CopyOptionTable table = {
      {"chunk_rows", LogicalType::BIGINT},
      {"compression", LogicalType::VARCHAR},
      {"compression_level", LogicalType::BIGINT},
  };
  return table;
}

void ZarrCopyOptions([[maybe_unused]] ClientContext& context, CopyOptionsInput& input) {
  kZarrCopyOptions().Register(input);
  ExportRowOrder::Register(input);
}

unique_ptr<FunctionData> ZarrBind([[maybe_unused]] ClientContext& context,
                                  CopyFunctionBindInput& input, const vector<Identifier>& names,
                                  const vector<LogicalType>& types) {
  if (names.empty()) {
    throw InvalidInputException(
        "COPY FORMAT zarr needs a query with at least one column: every column becomes an array");
  }
  auto bind = make_uniq<ZarrBindData>();
  bind->names = names;
  bind->types = types;
  for (idx_t column = 0; column < names.size(); column++) {
    const auto& name = names[column].GetIdentifierName();
    const auto& value_type = ValueType(types[column]);
    if (!IsSupportedValueType(value_type)) {
      throw InvalidInputException(
          "COPY FORMAT zarr cannot write column %s: the type %s has no array representation", name,
          value_type.ToString());
    }
    auto node = NodeName(name, column);
    for (const auto& used : bind->nodes) {
      if (used == node) {
        node += "_";
        node += std::to_string(column);
      }
    }
    bind->nodes.push_back(std::move(node));
  }
  bind->chunk_rows =
      static_cast<idx_t>(BoundedIntegerOption(input.info, "chunk_rows", 1024, 1, kMaxChunkRows));
  bind->order_column = ExportRowOrder::Bind(input.info, names);
  bind->compressor = ::hyleon::common::text::FoldAscii(StringOption(input.info, "compression", ""));
  if (!bind->compressor.empty() && bind->compressor != "zstd") {
    throw InvalidInputException("COMPRESSION only supports zstd, %s given", bind->compressor);
  }
  bind->compression_level = static_cast<int>(BoundedIntegerOption(
      input.info, "compression_level", 3, kCompressionLevels.first, kCompressionLevels.second));
  return bind;
}

unique_ptr<GlobalFunctionData> ZarrInitGlobal(ClientContext& context, FunctionData& data,
                                              const string& file_path) {
  auto& bind = data.Cast<ZarrBindData>();
  if (file_path.empty()) {
    throw InvalidInputException("COPY FORMAT zarr needs a group directory as its target");
  }
  RefuseEngineDirectoryOutput(file_path, "zarr");
  auto state = make_uniq<ZarrGlobalState>();
  state->path = file_path;
  state->rows.Open(context, bind.names, bind.types);
  return state;
}

unique_ptr<LocalFunctionData> ZarrInitLocal([[maybe_unused]] ExecutionContext& context,
                                            [[maybe_unused]] FunctionData& data) {
  return make_uniq<ZarrLocalState>();
}

void ZarrSink([[maybe_unused]] ExecutionContext& context, [[maybe_unused]] FunctionData& data,
              GlobalFunctionData& global, [[maybe_unused]] LocalFunctionData& local,
              DataChunk& input) {
  global.Cast<ZarrGlobalState>().rows.Append(input);
}

void ZarrCombine([[maybe_unused]] ExecutionContext& context, [[maybe_unused]] FunctionData& data,
                 [[maybe_unused]] GlobalFunctionData& global,
                 [[maybe_unused]] LocalFunctionData& local) {}

void ZarrFinalize(ClientContext& context, FunctionData& data, GlobalFunctionData& global) {
  auto& bind = data.Cast<ZarrBindData>();
  auto& state = global.Cast<ZarrGlobalState>();
  state.rows.Finish();
  const auto rows = state.rows.RowCount();
  if (rows == 0) {
    throw InvalidInputException("COPY FORMAT zarr needs at least one row to write an array");
  }
  auto& fs = FileSystem::GetFileSystem(context);
  const auto profile = ProfileExport(state.rows, bind.types);
  std::vector<ZarrColumnPlan> plans;
  plans.reserve(bind.names.size());
  for (idx_t column = 0; column < bind.names.size(); column++) {
    plans.push_back(PlanColumn(bind, profile[column], column));
  }
  EnsureDirectory(fs, state.path);
  for (const auto& plan : plans) {
    WriteColumn(fs, bind, state.rows, plan, rows, state.path);
  }
  WriteTextFile(fs, JoinStoragePath(state.path, ".zgroup"), "{\"zarr_format\": 2}");
  WriteTextFile(fs, JoinStoragePath(state.path, ".zattrs"), GroupAttrsJson(bind, rows));
}

}

void RegisterZarrCopy(ExtensionLoader& loader) {
  CopyFunction copy("zarr");
  copy.copy_options = ZarrCopyOptions;
  copy.copy_to_bind = ZarrBind;
  copy.copy_to_initialize_global = ZarrInitGlobal;
  copy.copy_to_initialize_local = ZarrInitLocal;
  copy.copy_to_sink = ZarrSink;
  copy.copy_to_combine = ZarrCombine;
  copy.copy_to_finalize = ZarrFinalize;
  loader.RegisterFunction(copy);
}

}
