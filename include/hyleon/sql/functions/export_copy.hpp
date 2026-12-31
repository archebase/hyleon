#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb/common/common.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector.hpp"
#include "hyleon/extension/copy_options.hpp"
#include "hyleon/sql/functions/export_vectors.hpp"

namespace duckdb {
class Appender;
class ClientContext;
class Connection;
class FileSystem;
class QueryResult;
}

namespace hyleon::sql {

using duckdb::Appender;
using duckdb::ClientContext;
using duckdb::Connection;
using duckdb::CopyInfo;
using duckdb::CopyOptionsInput;
using duckdb::DataChunk;
using duckdb::FileSystem;
using duckdb::Identifier;
using duckdb::LogicalType;
using duckdb::unique_ptr;
using duckdb::Value;
using duckdb::vector;

class ExportRowOrder {
public:
  static constexpr const char* kOptionName = "order_column";

  static void Register(CopyOptionsInput& input);
  static ExportRowOrder Bind(const CopyInfo& info, const vector<Identifier>& names);

  [[nodiscard]] bool operator==(const ExportRowOrder& other) const {
    return column_ == other.column_;
  }
  [[nodiscard]] std::string Expression() const;

private:
  std::string column_;
};

class ExportRowBuffer {
public:
  ExportRowBuffer() = default;
  ~ExportRowBuffer();
  ExportRowBuffer(const ExportRowBuffer&) = delete;
  ExportRowBuffer& operator=(const ExportRowBuffer&) = delete;
  ExportRowBuffer(ExportRowBuffer&&) = delete;
  ExportRowBuffer& operator=(ExportRowBuffer&&) = delete;

  void Open(ClientContext& context, const vector<Identifier>& names,
            const vector<LogicalType>& types);
  void Append(DataChunk& input);
  void Finish();

  idx_t RowCount() const;
  Connection& GetConnection() const;
  std::string QuotedColumn(idx_t index) const;
  std::string QuotedTable() const;
  std::string OrderedSelect(const std::string& columns, const ExportRowOrder& order) const;

private:
  unique_ptr<Connection> connection_;
  unique_ptr<Appender> appender_;
  mutable std::mutex lock_;
  std::string table_;
  vector<Identifier> names_;
  vector<LogicalType> types_;
  idx_t rows_ = 0;
};

void WriteTextFile(FileSystem& fs, const std::string& path, std::string_view bytes);
void EnsureDirectory(FileSystem& fs, const std::string& path);
void RefuseEngineDirectoryOutput(const std::string& file_path, const char* format);
Value QueryScalar(Connection& connection, const std::string& sql);
Value Unbox(const ExportColumn& column, idx_t row, const LogicalType& type);

struct ExportAggregate {
  idx_t scans = 0;
  uint64_t count = 0;
  std::vector<double> means;
  std::vector<double> stddevs;
  std::vector<double> mins;
  std::vector<double> maxes;
};

struct ExportColumnProfile {
  bool list = false;
  idx_t string_width = 0;
  uint64_t rows = 0;
  ExportAggregate value;
  std::vector<ExportAggregate> elements;
};

using ExportProfile = std::vector<ExportColumnProfile>;

idx_t ListLengthOf(const ExportColumnProfile& column, const std::string& name, const char* format);
idx_t StringWidthOf(const ExportColumnProfile& column, const char* format);
ExportProfile ProfileExport(const ExportRowBuffer& rows, const vector<LogicalType>& types);

std::string LeRobotDType(const LogicalType& type);
std::string ZarrDType(const LogicalType& type);
idx_t ZarrElementWidth(const LogicalType& type);
const LogicalType& ValueType(const LogicalType& type);
bool IsListType(const LogicalType& type);
bool IsSupportedValueType(const LogicalType& type);

}
