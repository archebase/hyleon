#pragma once

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/types.hpp"

#include "catch.hpp"

using namespace ::hyleon::pgwire;

namespace hyleon::testing {

inline CopyRequest CopyInto(const std::string& source, CopyOptions::Format format) {
  CopyRequest statement;
  statement.direction = CopyDirection::FromStdin;
  statement.source = source;
  statement.options.format = format;
  if (format == CopyOptions::Format::Csv) {
    statement.options.delimiter = ',';
  }
  return statement;
}

inline std::vector<CopyTargetColumn> TwoColumns() {
  CopyTargetColumn id;
  id.name = "a";
  id.type = duckdb::LogicalType::INTEGER;
  id.type_oid = pg_oid::kInt4;
  CopyTargetColumn text;
  text.name = "b";
  text.type = duckdb::LogicalType::VARCHAR;
  text.type_oid = pg_oid::kText;
  return {std::move(id), std::move(text)};
}

inline std::vector<CopyTargetColumn> ByteaColumns() {
  CopyTargetColumn id;
  id.name = "a";
  id.type = duckdb::LogicalType::INTEGER;
  id.type_oid = pg_oid::kInt4;
  CopyTargetColumn payload;
  payload.name = "b";
  payload.type = duckdb::LogicalType::BLOB;
  payload.type_oid = pg_oid::kBytea;
  return {std::move(id), std::move(payload)};
}

inline std::vector<std::filesystem::path> DirectoryEntries(const std::filesystem::path& directory) {
  std::vector<std::filesystem::path> entries;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    entries.push_back(entry.path());
  }
  std::sort(entries.begin(), entries.end());
  return entries;
}

inline duckdb::shared_ptr<duckdb::DuckDB> OpenDatabase(const std::string& database_path) {
  if (database_path.empty()) {
    return duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr);
  }
  return duckdb::make_shared_ptr<duckdb::DuckDB>(database_path);
}

struct CopyTableSetup {
  std::string statement = "CREATE TABLE t (a INTEGER, b VARCHAR)";
  std::string database_path;
};

class CopyTable {
public:
  explicit CopyTable(const CopyTableSetup& setup = {})
      : database_(OpenDatabase(setup.database_path)),
        connection_(std::make_unique<duckdb::Connection>(*database_)) {
    REQUIRE((!connection_->Query(setup.statement)->HasError()));
  }

  duckdb::Connection& Connection() {
    return *connection_;
  }

  duckdb::DuckDB& Database() {
    return *database_;
  }

private:
  duckdb::shared_ptr<duckdb::DuckDB> database_;
  std::unique_ptr<duckdb::Connection> connection_;
};

class CopyInSession {
public:
  explicit CopyInSession(
      const CopyRequest& statement, std::vector<CopyTargetColumn> columns = TwoColumns(),
      const std::string& table_statement = "CREATE TABLE t (a INTEGER, b VARCHAR)",
      const std::optional<CopyTempFiles>& temp_files = std::nullopt,
      const std::string& database_path = "")
      : table_(CopyTableSetup{table_statement, database_path}),
        writer_(statement, std::move(columns), temp_files.value_or(CopyTempFiles{})) {
    REQUIRE(writer_.Valid());
    REQUIRE(writer_.SupportsFormat(error_));
  }

  void Write(const std::string& payload) {
    REQUIRE(writer_.Write(payload, message_));
    REQUIRE(message_.message.empty());
  }

  bool TryWrite(std::string_view payload) {
    return writer_.Write(payload, message_);
  }

  void Load(uint64_t rows) {
    REQUIRE(writer_.Load(table_.Connection(), error_));
    REQUIRE(error_.message.empty());
    REQUIRE((writer_.Rows() == rows));
  }

  bool TryLoad() {
    return writer_.Load(table_.Connection(), error_);
  }

  [[nodiscard]] const CopyError& Error() const {
    return error_;
  }

  duckdb::Connection& Connection() {
    return table_.Connection();
  }

  auto Query(const std::string& query) {
    auto result = table_.Connection().Query(query);
    REQUIRE((!result->HasError()));
    return result;
  }

private:
  CopyTable table_;
  CopyInWriter writer_;
  CopyError error_;
  CopyError message_;
};

}
