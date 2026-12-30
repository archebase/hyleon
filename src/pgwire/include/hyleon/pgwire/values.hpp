#pragma once

#include <optional>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/common/failure/errors.hpp"
using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {

void ReleaseFreedMemory();

struct ColumnDescription {
  std::string name;
  duckdb::LogicalType type;
};

struct CellRef {
  duckdb::idx_t column = 0;
  duckdb::idx_t row = 0;
};

class ResultStream {
public:
  ResultStream() = default;
  ~ResultStream() = default;

  ResultStream(const ResultStream&) = delete;
  ResultStream(ResultStream&&) = delete;
  ResultStream& operator=(const ResultStream&) = delete;
  ResultStream& operator=(ResultStream&&) = delete;

  std::optional<FailureReport> Start(duckdb::PreparedStatement& statement,
                                     duckdb::vector<duckdb::Value>& params,
                                     std::vector<ColumnDescription>& columns);

  bool Next(std::optional<FailureReport>& failure);

  [[nodiscard]] duckdb::idx_t Rows() const {
    return chunk_ == nullptr ? 0 : chunk_->size();
  }

  [[nodiscard]] duckdb::Value GetValue(CellRef cell) const {
    return chunk_->GetValue(cell.column, cell.row);
  }

  [[nodiscard]] const duckdb::Vector& Column(duckdb::idx_t column) const {
    return chunk_->data[column];
  }

  [[nodiscard]] bool IsNull(CellRef cell) const {
    return !duckdb::FlatVector::Validity(Column(cell.column)).RowIsValid(cell.row);
  }

  [[nodiscard]] duckdb::idx_t RowsChanged() const;

private:
  duckdb::unique_ptr<duckdb::QueryResultStream<duckdb::ChunkFormat>> stream_;
  duckdb::unique_ptr<duckdb::QueryResult> collected_;
  duckdb::unique_ptr<duckdb::DataChunk> chunk_;
  bool reports_changed_rows_ = false;
  bool changed_rows_read_ = false;
  duckdb::idx_t rows_changed_ = 0;
  duckdb::idx_t unflushed_bytes_ = 0;
};

duckdb::Value FirstValue(duckdb::QueryResult& result);

}
