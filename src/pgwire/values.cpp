#include "hyleon/pgwire/values.hpp"

#include <cstdint>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/helper.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/prepared_statement.hpp>
#include <duckdb/main/query_result_stream.hpp>
#include <duckdb/main/result_format.hpp>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "hyleon/common/failure/errors.hpp"

#if defined(__APPLE__)
#include <malloc/malloc.h>
#endif

#include "duckdb/common/allocator.hpp"
using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {

namespace {

constexpr duckdb::idx_t kReleaseBytes = 64ULL * 1024 * 1024;

std::vector<ColumnDescription> ColumnsOf(const duckdb::QueryResult& result) {
  const auto& types = result.GetTypes();
  const auto& names = result.GetNames();
  std::vector<ColumnDescription> columns;
  columns.reserve(types.size());
  for (duckdb::idx_t i = 0; i < types.size(); i++) {
    ColumnDescription column;
    column.name = names[i].GetIdentifierName();
    column.type = types[i];
    columns.push_back(std::move(column));
  }
  return columns;
}

void DriveUntilMetadata(duckdb::QueryResult& pending) {
  while (!pending.MetadataAvailable()) {
    const duckdb::QueryResultState state = pending.ExecuteTask();
    if (pending.HasError() || state == duckdb::QueryResultState::EXECUTION_ERROR) {
      return;
    }
    if (duckdb::IsTerminal(state)) {
      return;
    }
    pending.WaitForTask();
  }
}

}

std::optional<FailureReport> ResultStream::Start(duckdb::PreparedStatement& statement,
                                                 duckdb::vector<duckdb::Value>& params,
                                                 std::vector<ColumnDescription>& columns) {
  auto pending = statement.Submit(params);
  if (pending == nullptr) {
    return DescribeFailure("the statement could not be run");
  }
  if (pending->HasError()) {
    return DescribeFailure(&pending->GetErrorObject());
  }
  if (!pending->MetadataAvailable()) {
    try {
      DriveUntilMetadata(*pending);
    } catch (const std::exception& error) {
      return DescribeFailure(error, "the statement could not be run");
    }
    if (pending->HasError()) {
      return DescribeFailure(&pending->GetErrorObject());
    }
  }
  reports_changed_rows_ =
      pending->GetStatementProperties().return_type == duckdb::StatementReturnType::CHANGED_ROWS &&
      pending->ColumnCount() > 0;
  columns = ColumnsOf(*pending);
  if (pending->HasBufferedData()) {
    stream_ = duckdb::make_uniq<duckdb::QueryResultStream<duckdb::ChunkFormat>>(std::move(pending));
  } else {
    collected_ = std::move(pending);
  }
  return std::nullopt;
}

bool ResultStream::Next(std::optional<FailureReport>& failure) {
  chunk_ = nullptr;
  if (collected_ != nullptr) {
    chunk_ = collected_->Fetch<duckdb::ChunkFormat>();
    if (chunk_ == nullptr) {
      if (collected_->HasError()) {
        failure = DescribeFailure(&collected_->GetErrorObject());
      }
      return false;
    }
  } else {
    chunk_ = stream_->Fetch();
    if (chunk_ == nullptr) {
      if (stream_->HasError()) {
        failure = DescribeFailure(&stream_->GetErrorObject());
      }
      return false;
    }
    chunk_->Flatten();
  }
  if (reports_changed_rows_ && !changed_rows_read_ && chunk_->size() > 0) {
    changed_rows_read_ = true;
    rows_changed_ = static_cast<duckdb::idx_t>(chunk_->GetValue(0, 0).GetValue<int64_t>());
  }
  unflushed_bytes_ += chunk_->GetDataSize();
  if (unflushed_bytes_ >= kReleaseBytes) {
    unflushed_bytes_ = 0;
    ReleaseFreedMemory();
  }
  return true;
}

void ReleaseFreedMemory() {
  duckdb::Allocator::FlushAll();
#if defined(__APPLE__)
  malloc_zone_pressure_relief(nullptr, 0);
#endif
}

duckdb::idx_t ResultStream::RowsChanged() const {
  return rows_changed_;
}

duckdb::Value FirstValue(duckdb::QueryResult& result) {
  if (result.RowCount() == 0) {
    return duckdb::Value();
  }
  return result.Collection<duckdb::ChunkFormat>().GetValue(0, 0);
}

}
