#include "duckdb/hyleon/functions/exporting/export_copy.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/hyleon/extension/copy_options.hpp"
#include "duckdb/hyleon/functions/exporting/export_query.hpp"
#include "duckdb/hyleon/functions/exporting/export_vectors.hpp"
#include "duckdb/hyleon/storage/io_transfer.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/string_util.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::exporting {

namespace {

std::atomic<int64_t>& NextRowBufferId() {
  static std::atomic<int64_t> next_row_buffer_id{0};
  return next_row_buffer_id;
}

struct ExportTypeEntry {
  LogicalTypeId id;
  const char* lerobot_dtype;
  const char* zarr_dtype;
  idx_t zarr_element_width;
};

const std::array<ExportTypeEntry, 12> kExportTypes = {{
    {LogicalTypeId::BOOLEAN, "bool", "|b1", 1},
    {LogicalTypeId::TINYINT, "int8", "<i1", 1},
    {LogicalTypeId::SMALLINT, "int16", "<i2", 2},
    {LogicalTypeId::INTEGER, "int32", "<i4", 4},
    {LogicalTypeId::BIGINT, "int64", "<i8", 8},
    {LogicalTypeId::UTINYINT, "uint8", "<u1", 1},
    {LogicalTypeId::USMALLINT, "uint16", "<u2", 2},
    {LogicalTypeId::UINTEGER, "uint32", "<u4", 4},
    {LogicalTypeId::UBIGINT, "uint64", "<u8", 8},
    {LogicalTypeId::FLOAT, "float32", "<f4", 4},
    {LogicalTypeId::DOUBLE, "float64", "<f8", 8},
    {LogicalTypeId::VARCHAR, "string", "<U", 0},
}};

const ExportTypeEntry* FindExportType(LogicalTypeId id) {
  const auto* const entry = std::ranges::find(kExportTypes, id, &ExportTypeEntry::id);
  return entry == kExportTypes.end() ? nullptr : entry;
}

}

ExportRowBuffer::~ExportRowBuffer() {
  try {
    Finish();
  } catch (...) {
    HyleonDescribeCaughtException("the export row buffer could not be finished");
  }
}

void ExportRowBuffer::Open(ClientContext& context, const vector<Identifier>& names,
                           const vector<LogicalType>& types) {
  if (appender_) {
    throw InternalException("the export row buffer was opened twice");
  }
  connection_ = make_uniq<Connection>(*context.db);
  table_ = "__hyleon_export_" + std::to_string(NextRowBufferId().fetch_add(1));
  std::string sql = "CREATE TEMP TABLE " + SQLQuotedIdentifier::ToString(table_) + " (";
  for (idx_t column = 0; column < names.size(); column++) {
    if (column > 0) {
      sql += ", ";
    }
    sql += SQLQuotedIdentifier::ToString(names[column].GetIdentifierName()) + " " +
           types[column].ToString();
  }
  sql += ")";
  QueryOrThrow(*connection_, sql, "the export could not open its row buffer");
  names_ = names;
  types_ = types;
  appender_ = make_uniq<Appender>(*connection_, Identifier(table_));
}

void ExportRowBuffer::Append(DataChunk& input) {
  const std::lock_guard<std::mutex> guard(lock_);
  if (!appender_) {
    throw InternalException("the export row buffer is closed");
  }
  appender_->AppendDataChunk(input);
  rows_ += input.size();
}

void ExportRowBuffer::Finish() {
  const std::lock_guard<std::mutex> guard(lock_);
  if (appender_) {
    appender_->Close();
    appender_.reset();
  }
}

idx_t ExportRowBuffer::RowCount() const {
  const std::lock_guard<std::mutex> guard(lock_);
  return rows_;
}

Connection& ExportRowBuffer::GetConnection() const {
  if (!connection_) {
    throw InternalException("the export row buffer is not open");
  }
  return *connection_;
}

std::string ExportRowBuffer::QuotedColumn(idx_t index) const {
  return SQLQuotedIdentifier::ToString(names_.at(index).GetIdentifierName());
}

std::string ExportRowBuffer::QuotedTable() const {
  return SQLQuotedIdentifier::ToString(table_);
}

std::string ExportRowBuffer::OrderedSelect(const std::string& columns,
                                           const ExportRowOrder& order) const {
  return "SELECT " + columns + " FROM " + QuotedTable() + " ORDER BY " + order.Expression();
}

void WriteTextFile(FileSystem& fs, const std::string& path, std::string_view bytes) {
  if (fs.FileExists(path)) {
    throw IOException("the export cannot write %s: the path already exists", path);
  }
  StageIntoFile(fs, path, {}, [&](FileHandle& handle) { WriteAll(handle, bytes, path); });
}

void EnsureDirectory(FileSystem& fs, const std::string& path) {
  if (path.empty() || FileSystem::IsRemoteFile(path)) {
    return;
  }
  fs.CreateDirectoriesRecursive(path);
}

Value Unbox(const ExportColumn& column, idx_t row, const LogicalType& type) {
  if (!column.Valid(row)) {
    return Value(type);
  }
  if (type.InternalType() == PhysicalType::LIST) {
    const auto entry = column.Entry(row);
    vector<Value> children;
    children.reserve(NumericCast<size_t>(entry.length));
    for (idx_t index = 0; index < entry.length; index++) {
      children.push_back(Unbox(column.Child(), entry.offset + index, ListType::GetChildType(type)));
    }
    return {Value::LIST(ListType::GetChildType(type), std::move(children))};
  }
  if (type.id() == LogicalTypeId::VARCHAR) {
    return {column.Text(row).GetString()};
  }
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
      return Value::BOOLEAN(column.Number<bool>(row));
    case LogicalTypeId::TINYINT:
      return Value::TINYINT(column.Number<int8_t>(row));
    case LogicalTypeId::SMALLINT:
      return Value::SMALLINT(column.Number<int16_t>(row));
    case LogicalTypeId::INTEGER:
      return Value::INTEGER(column.Number<int32_t>(row));
    case LogicalTypeId::BIGINT:
      return Value::BIGINT(column.Number<int64_t>(row));
    case LogicalTypeId::UTINYINT:
      return Value::UTINYINT(column.Number<uint8_t>(row));
    case LogicalTypeId::USMALLINT:
      return Value::USMALLINT(column.Number<uint16_t>(row));
    case LogicalTypeId::UINTEGER:
      return Value::UINTEGER(column.Number<uint32_t>(row));
    case LogicalTypeId::UBIGINT:
      return Value::UBIGINT(column.Number<uint64_t>(row));
    case LogicalTypeId::FLOAT:
      return Value::FLOAT(column.Number<float>(row));
    case LogicalTypeId::DOUBLE:
      return Value::DOUBLE(column.Number<double>(row));
    default:
      throw InternalException("the export cannot read back a %s value", type.ToString());
  }
}

Value QueryScalar(Connection& connection, const std::string& sql) {
  const auto result = QueryOrThrow(connection, sql, "the export could not inspect its rows");
  const auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) {
    return Value();
  }
  const auto column = ExportColumn(*chunk, 0);
  return Unbox(column, 0, chunk->data[0].GetType());
}

idx_t ListLengthOf(const ExportColumnProfile& column, const std::string& name, const char* format) {
  const auto& aggregate = column.value;
  if (aggregate.mins.empty() || aggregate.maxes.empty() || aggregate.count == 0) {
    throw InvalidInputException("COPY FORMAT %s cannot describe column %s: every row is NULL",
                                format, name);
  }
  const auto minimum_length = static_cast<int64_t>(aggregate.mins[0]);
  const auto maximum_length = static_cast<int64_t>(aggregate.maxes[0]);
  if (maximum_length != minimum_length) {
    throw InvalidInputException(
        "COPY FORMAT %s cannot describe column %s: its rows carry %lld and %lld values, and a "
        "column has one shape",
        format, name, minimum_length, maximum_length);
  }
  if (maximum_length <= 0) {
    throw InvalidInputException(
        "COPY FORMAT %s cannot describe column %s: its rows carry no values", format, name);
  }
  return static_cast<idx_t>(maximum_length);
}

idx_t StringWidthOf(const ExportColumnProfile& column, const char* format) {
  if (column.string_width == 0) {
    throw InvalidInputException("COPY FORMAT %s could not measure a string column", format);
  }
  return column.string_width;
}

namespace {

constexpr idx_t kAggregatesPerScan = 4;

struct ExportProfileScan {
  ExportAggregate* target = nullptr;
  std::string value;
  std::string marker;
};

std::string Quoted(const std::string& name) {
  return SQLQuotedIdentifier::ToString(name);
}

std::string Alias(const std::string& expression, const std::string& name) {
  return expression + " AS " + Quoted(name);
}

constexpr idx_t kScanColumn = 0;
constexpr idx_t kCountColumn = 1;
constexpr idx_t kMeanColumn = 2;
constexpr idx_t kStddevColumn = 3;
constexpr idx_t kMinColumn = 4;
constexpr idx_t kMaxColumn = 5;

constexpr idx_t kElementColumn = 0;
constexpr idx_t kElementPositionColumn = 1;
constexpr idx_t kElementCountColumn = 2;
constexpr idx_t kElementMeanColumn = 3;
constexpr idx_t kElementStddevColumn = 4;
constexpr idx_t kElementMinColumn = 5;
constexpr idx_t kElementMaxColumn = 6;

struct AggregateColumns {
  idx_t count = 0;
  idx_t mean = 0;
  idx_t stddev = 0;
  idx_t minimum = 0;
  idx_t maximum = 0;
};

struct AggregateReader {
  AggregateReader(DataChunk& chunk, const AggregateColumns& columns)
      : count(ExportColumn(chunk, columns.count)),
        mean(ExportColumn(chunk, columns.mean)),
        stddev(ExportColumn(chunk, columns.stddev)),
        minimum(ExportColumn(chunk, columns.minimum)),
        maximum(ExportColumn(chunk, columns.maximum)) {}

  void Read(idx_t row, ExportAggregate& aggregate) const {
    aggregate.count = static_cast<uint64_t>(count.Integer(row));
    aggregate.means.push_back(mean.Valid(row) ? mean.AsDouble(row) : 0.0);
    aggregate.stddevs.push_back(stddev.Valid(row) ? stddev.AsDouble(row) : 0.0);
    aggregate.mins.push_back(minimum.Valid(row) ? minimum.AsDouble(row) : 0.0);
    aggregate.maxes.push_back(maximum.Valid(row) ? maximum.AsDouble(row) : 0.0);
  }

  ExportColumn count;
  ExportColumn mean;
  ExportColumn stddev;
  ExportColumn minimum;
  ExportColumn maximum;
};

constexpr AggregateColumns kRowAggregateColumns{kCountColumn, kMeanColumn, kStddevColumn,
                                                kMinColumn, kMaxColumn};
constexpr AggregateColumns kElementAggregateColumns{kElementCountColumn, kElementMeanColumn,
                                                    kElementStddevColumn, kElementMinColumn,
                                                    kElementMaxColumn};

std::string ElementStatement(const std::string& branches) {
  return "SELECT " + Quoted("column") + ", CAST(" + Quoted("position") + " AS BIGINT) AS " +
         Quoted("position") + ", count(*) AS " + Quoted("rows") + ", avg(" + Quoted("element") +
         ") AS " + Quoted("avg") + ", stddev_pop(" + Quoted("element") + ") AS " +
         Quoted("stddev_pop") + ", min(" + Quoted("element") + ") AS " + Quoted("min") + ", max(" +
         Quoted("element") + ") AS " + Quoted("max") + " FROM (SELECT " + Quoted("column") + ", " +
         Quoted("position") + ", CAST(" + Quoted("element") + " AS DOUBLE) AS " +
         Quoted("element") + " FROM (SELECT " + Quoted("column") + ", unnest(CAST(" +
         Quoted("cell") + " AS DOUBLE[])) AS " + Quoted("element") + ", unnest(range(len(" +
         Quoted("cell") + "))) AS " + Quoted("position") + " FROM (" + branches +
         ") cells) unrolled) expanded " + "GROUP BY " + Quoted("column") + ", " +
         Quoted("position") + " ORDER BY " + Quoted("column") + ", " + Quoted("position");
}

std::string ProfileStatement(const std::vector<ExportProfileScan>& scans,
                             const std::string& table) {
  if (scans.empty()) {
    return {};
  }
  std::string unpivoted;
  for (idx_t index = 0; index < scans.size(); index++) {
    if (index > 0) {
      unpivoted += " UNION ALL ";
    }
    unpivoted += "SELECT CAST(" + std::to_string(index) + " AS BIGINT) AS " + Quoted("scan") +
                 ", " + Alias(scans[index].value, "value") + ", " +
                 Alias(scans[index].marker, "marker") + " FROM " + table;
  }
  return "SELECT " + Quoted("scan") + ", count(*) AS " + Quoted("rows") + ", avg(" +
         Quoted("value") + ") AS " + Quoted("avg") + ", stddev_pop(" + Quoted("value") + ") AS " +
         Quoted("stddev_pop") + ", min(" + Quoted("value") + ") AS " + Quoted("min") + ", max(" +
         Quoted("value") + ") AS " + Quoted("max") + " FROM (" + unpivoted + ") unpivoted WHERE " +
         Quoted("marker") + " IS NOT NULL GROUP BY " + Quoted("scan");
}

}

namespace {

struct ProfileState {
  std::vector<ExportAggregate> widths;
  std::vector<ExportAggregate> lengths;
  std::vector<ExportAggregate> values;
  std::vector<std::vector<ExportAggregate>> elements;

  explicit ProfileState(idx_t column_count)
      : widths(column_count), lengths(column_count), values(column_count), elements(column_count) {}
};

bool IsList(const vector<LogicalType>& types, idx_t column) {
  return IsListType(types[column]);
}

bool IsValue(const vector<LogicalType>& types, idx_t column) {
  const auto& value_type = ValueType(types[column]);
  return IsSupportedValueType(value_type) && value_type.id() != LogicalTypeId::VARCHAR;
}

bool HasElements(const vector<LogicalType>& types, idx_t column) {
  return IsList(types, column) && IsValue(types, column);
}

std::vector<ExportProfileScan> RowScans(const ExportRowBuffer& rows,
                                        const vector<LogicalType>& types, ProfileState& state) {
  const auto column_count = static_cast<idx_t>(types.size());
  std::vector<ExportProfileScan> scans;
  auto add_scan = [&](const std::string& expression, ExportAggregate& target) {
    scans.push_back({&target, expression, expression});
  };
  for (idx_t column = 0; column < column_count; column++) {
    const auto quoted = rows.QuotedColumn(column);
    const bool length =
        IsList(types, column) || ValueType(types[column]).id() == LogicalTypeId::VARCHAR;
    add_scan(length ? "len(" + quoted + ")" : "CAST(" + quoted + " AS DOUBLE)",
             state.widths[column]);
  }
  for (idx_t column = 0; column < column_count; column++) {
    if (HasElements(types, column)) {
      const auto length = "len(" + rows.QuotedColumn(column) + ")";
      add_scan(length, state.lengths[column]);
    }
  }
  for (idx_t column = 0; column < column_count; column++) {
    if (IsValue(types, column) && !IsList(types, column)) {
      add_scan("CAST(" + rows.QuotedColumn(column) + " AS DOUBLE)", state.values[column]);
    }
  }
  return scans;
}

void ReadRowAggregates(const ExportRowBuffer& rows, const vector<LogicalType>& types,
                       ProfileState& state) {
  const auto scans = RowScans(rows, types, state);
  const auto result =
      QueryOrThrow(rows.GetConnection(), ProfileStatement(scans, rows.QuotedTable()),
                   "the export could not inspect its rows");
  while (true) {
    const auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    const auto scan_column = ExportColumn(*chunk, kScanColumn);
    const auto reader = AggregateReader(*chunk, kRowAggregateColumns);
    for (idx_t row = 0; row < chunk->size(); row++) {
      const auto index = static_cast<idx_t>(scan_column.Integer(row));
      if (index >= scans.size()) {
        continue;
      }
      auto& aggregate = *scans[index].target;
      aggregate.scans = kAggregatesPerScan;
      reader.Read(row, aggregate);
    }
  }
}

std::vector<idx_t> ElementColumns(const vector<LogicalType>& types, ProfileState& state) {
  const auto column_count = static_cast<idx_t>(types.size());
  std::vector<idx_t> element_columns;
  for (idx_t column = 0; column < column_count; column++) {
    if (!HasElements(types, column) || state.lengths[column].maxes.empty()) {
      continue;
    }
    const auto dimension = static_cast<idx_t>(state.lengths[column].maxes[0]);
    if (dimension == 0) {
      continue;
    }
    element_columns.push_back(column);
    state.elements[column].assign(dimension, ExportAggregate{});
  }
  return element_columns;
}

void ReadElementAggregates(const ExportRowBuffer& rows, const std::vector<idx_t>& element_columns,
                           ProfileState& state) {
  std::string branches;
  for (idx_t index = 0; index < element_columns.size(); index++) {
    if (index > 0) {
      branches += " UNION ALL ";
    }
    branches += "SELECT CAST(" + std::to_string(index) + " AS BIGINT) AS " + Quoted("column") +
                ", " + Alias(rows.QuotedColumn(element_columns[index]), "cell") + " FROM " +
                rows.QuotedTable();
  }
  const auto result = QueryOrThrow(rows.GetConnection(), ElementStatement(branches),
                                   "the export could not inspect its rows");
  while (true) {
    const auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    const auto which_column = ExportColumn(*chunk, kElementColumn);
    const auto position_column = ExportColumn(*chunk, kElementPositionColumn);
    const auto reader = AggregateReader(*chunk, kElementAggregateColumns);
    for (idx_t row = 0; row < chunk->size(); row++) {
      const auto which = static_cast<idx_t>(which_column.Integer(row));
      const auto position = static_cast<idx_t>(position_column.Integer(row));
      auto& column_elements = state.elements[element_columns[which]];
      if (position >= column_elements.size()) {
        continue;
      }
      auto& aggregate = column_elements[position];
      aggregate.scans = 1;
      reader.Read(row, aggregate);
    }
  }
}

ExportProfile ColumnsProfile(const vector<LogicalType>& types, ProfileState& state) {
  const auto column_count = static_cast<idx_t>(types.size());
  ExportProfile profile(column_count);
  for (idx_t column = 0; column < column_count; column++) {
    ExportColumnProfile& entry = profile[column];
    entry.list = IsList(types, column);
    const auto& width = state.widths[column];
    const auto max_width = width.maxes.empty() ? 0.0 : width.maxes[0];
    if (std::isfinite(max_width) && max_width > 0.0) {
      const auto width_limit = static_cast<double>(std::numeric_limits<idx_t>::max());
      entry.string_width = max_width >= width_limit ? std::numeric_limits<idx_t>::max()
                                                    : static_cast<idx_t>(max_width);
    }
    if (entry.string_width == 0 && !width.mins.empty()) {
      entry.string_width = 1;
    }
    if (HasElements(types, column)) {
      entry.value = state.lengths[column];
      entry.elements = state.elements[column];
    } else if (IsValue(types, column)) {
      entry.value = state.values[column];
    }
    entry.rows = entry.value.count;
  }
  return profile;
}

}

ExportProfile ProfileExport(const ExportRowBuffer& rows, const vector<LogicalType>& types) {
  ProfileState state(static_cast<idx_t>(types.size()));
  ReadRowAggregates(rows, types, state);
  const auto element_columns = ElementColumns(types, state);
  if (!element_columns.empty()) {
    ReadElementAggregates(rows, element_columns, state);
  }
  return ColumnsProfile(types, state);
}

void RefuseEngineDirectoryOutput(const std::string& file_path, const char* format) {
  const std::string name = PathBasename(file_path);
  if (name.size() < 7 || !HasPrefix(name, "data_") || name.back() != '.') {
    return;
  }
  for (size_t index = 5; index + 1 < name.size(); index++) {
    if (!::hyleon::common::text::IsDecimalDigit(name[index])) {
      return;
    }
  }
  throw InvalidInputException(
      "COPY FORMAT %s writes the target directory itself, and the engine handed it the generated "
      "file %s: an ORDER_BY (or PER_THREAD_OUTPUT/PARTITION_BY) option turned this copy into a "
      "directory output. Drop it, or order the rows with ORDER_COLUMN '<selected column>'.",
      format, name);
}

std::string LeRobotDType(const LogicalType& type) {
  const auto* entry = FindExportType(type.id());
  if (entry == nullptr) {
    return {};
  }
  return entry->lerobot_dtype;
}

std::string ZarrDType(const LogicalType& type) {
  const auto* entry = FindExportType(type.id());
  if (entry == nullptr) {
    return {};
  }
  return entry->zarr_dtype;
}

idx_t ZarrElementWidth(const LogicalType& type) {
  const auto* entry = FindExportType(type.id());
  if (entry == nullptr) {
    return 0;
  }
  return entry->zarr_element_width;
}

const LogicalType& ValueType(const LogicalType& type) {
  if (type.id() == LogicalTypeId::LIST) {
    return ListType::GetChildType(type);
  }
  return type;
}

bool IsListType(const LogicalType& type) {
  return type.id() == LogicalTypeId::LIST;
}

bool IsSupportedValueType(const LogicalType& type) {
  return FindExportType(type.id()) != nullptr;
}

void ExportRowOrder::Register(CopyOptionsInput& input) {
  input.options[kOptionName] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
}

ExportRowOrder ExportRowOrder::Bind(const CopyInfo& info, const vector<Identifier>& names) {
  ExportRowOrder order;
  order.column_ = StringOption(info, kOptionName, "");
  if (!order.column_.empty() &&
      FindColumn(names, order.column_.c_str()) == DConstants::INVALID_INDEX) {
    throw InvalidInputException(
        "ORDER_COLUMN names the column %s, which the COPY query does not select", order.column_);
  }
  return order;
}

std::string ExportRowOrder::Expression() const {
  if (column_.empty()) {
    return "rowid";
  }
  return SQLQuotedIdentifier::ToString(column_);
}

}
