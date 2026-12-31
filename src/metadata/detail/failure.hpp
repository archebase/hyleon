#pragma once

#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/transaction_failure.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

using namespace ::hyleon::common;
namespace hyleon::metadata::detail {}
using namespace ::hyleon::metadata::detail;

namespace hyleon::metadata {

using ::hyleon::common::MergeTransactionFailure;
using ::hyleon::common::TransactionFailure;
using ::hyleon::common::TransactionFailureSqlstate;
using ::hyleon::common::TransactionStatementFailure;

template <class Rollback>
::hyleon::common::FailureReport CleanupTransactionFailure(Rollback&& rollback,
                                                          std::string_view transaction_name,
                                                          std::string_view unreported_reason,
                                                          std::string& broken_reason) {
  try {
    return std::forward<Rollback>(rollback)();
  } catch (...) {
    const std::exception_ptr thrown_error = std::current_exception();
    const ::hyleon::common::FailureReport thrown =
        ::hyleon::common::DescribeCaughtException(unreported_reason);
    broken_reason =
        "metadata: " + ::hyleon::common::CleanupFailure(transaction_name) + ": " + thrown.message;
    const ::hyleon::common::FailureReport cleanup{
        broken_reason, std::string(TransactionFailureSqlstate(thrown.sqlstate))};
    if (::hyleon::common::IsFatalException(thrown_error)) {
      throw duckdb::FatalException("metadata: a fatal error escaped " + cleanup.message);
    }
    return cleanup;
  }
}

inline int64_t ParseMetadataInteger(const std::string& text, std::string_view where) {
  if (text.empty()) {
    throw MetadataError("metadata: " + std::string(where) +
                        " holds no text to read an integer from");
  }
  int64_t value = 0;
  if (!::hyleon::common::ParseDecimalInteger(text, value)) {
    throw MetadataError("metadata: " + std::string(where) + " holds '" + text +
                        "', which is not a decimal integer");
  }
  return value;
}

inline std::string DescribeCurrentException() {
  const std::exception_ptr thrown = std::current_exception();
  if (::hyleon::common::IsFatalException(thrown)) {
    std::rethrow_exception(thrown);
  }
  return ::hyleon::common::DescribeCaughtException("metadata: the transaction body failed").message;
}

inline std::string OpenMetadataDatabaseFailure(const std::string& path, const std::string& reason) {
  return "metadata: cannot open the DuckDB metadata database '" + path + "': " + reason +
         " (the duckdb backend keeps an exclusive lock on its registry file, so one registry is "
         "served by one process at a time; use the postgres backend when several processes must "
         "share one)";
}

inline bool IsUniqueConstraintViolation(const std::string& message) {
  return message.find("violates unique constraint") != std::string::npos ||
         message.find("violates primary key constraint") != std::string::npos ||
         message.find("PRIMARY KEY or UNIQUE constraint violation") != std::string::npos;
}

inline std::string PgErrorText(const char* message) {
  return std::string(::hyleon::common::TrimTrailingNewlines(
      message != nullptr ? std::string_view(message) : std::string_view()));
}

struct MetadataRestoreNameClash {};

inline void ValidateStatisticsRetention(int64_t retention, int64_t minimum) {
  if (retention >= minimum && retention <= kMaximumStatisticsRetention) {
    return;
  }
  throw MetadataError("metadata: statistics_retention must be between " + std::to_string(minimum) +
                          " and " + std::to_string(kMaximumStatisticsRetention) + ", not " +
                          std::to_string(retention),
                      ::hyleon::common::kInvalidParameterValue);
}

inline void ValidatePartitionBounds(int64_t lower, int64_t upper) {
  if (lower >= upper) {
    throw MetadataError("metadata: partition lower bound must be less than upper bound");
  }
}

inline void ValidatePartitionSpec(const PartitionSpecInfo& spec) {
  if (spec.table_id <= 0 || spec.partition_column.empty() || spec.partition_method != "RANGE") {
    throw MetadataError("metadata: invalid partition specification");
  }
}

inline MetadataError UnexpectedConstraintViolation(std::string_view what) {
  return MetadataError("metadata: cannot " + std::string(what) +
                       ": the statement reported a constraint violation it does not have");
}

inline MetadataError MetadataTransactionConflict() {
  return {"metadata: transaction conflict", ::hyleon::common::kSerializationFailure};
}

inline MetadataError MetadataTransactionDisappearedBeforePrepare() {
  return {"metadata: transaction disappeared before prepare",
          ::hyleon::common::kSerializationFailure};
}

}
