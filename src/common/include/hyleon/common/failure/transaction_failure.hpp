#pragma once

#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/numeric_text.hpp"

#include <algorithm>
#include <string>
#include <string_view>
using namespace ::hyleon::common::text;

namespace hyleon::common::failure {
using namespace ::duckdb;

inline bool IsSqlstate(std::string_view candidate) {
  return candidate.size() == 5 && std::ranges::all_of(candidate, [](char character) {
           return IsDecimalDigit(character) || IsAsciiUpper(character);
         });
}

inline std::string_view TransactionFailureSqlstate(std::string_view candidate) {
  if (IsSqlstate(candidate)) {
    return candidate;
  }
  return sqlstate::kInternalError;
}

inline std::string TransactionStatementFailure(std::string_view statement,
                                               const std::string& detail) {
  return std::string(statement) + " failed: " + detail;
}

inline std::string TransactionStatementFailure(std::string_view statement,
                                               std::string_view sqlstate,
                                               const std::string& detail) {
  return TransactionStatementFailure(statement, detail) + " (SQLSTATE " + std::string(sqlstate) +
         ")";
}

inline std::string TransactionStatementFailure(std::string_view statement,
                                               duckdb::ExceptionType type,
                                               const std::string& detail) {
  return TransactionStatementFailure(statement, SqlStateFor(type, detail), detail);
}

inline std::string CleanupFailure(std::string_view detail) {
  return "the " + std::string(detail) + " transaction could not be cleaned up";
}

inline FailureReport TransactionFailure(std::string_view statement, std::string_view sqlstate,
                                        const std::string& detail) {
  FailureReport failure;
  failure.message = sqlstate.empty() ? TransactionStatementFailure(statement, detail)
                                     : TransactionStatementFailure(statement, sqlstate, detail);
  failure.sqlstate = std::string(TransactionFailureSqlstate(sqlstate));
  return failure;
}

inline FailureReport TransactionFailure(std::string_view statement, duckdb::ExceptionType type,
                                        const std::string& detail) {
  return TransactionFailure(statement, SqlStateFor(type, detail), detail);
}

inline std::string MergeTransactionFailure(std::string_view original, std::string_view detail,
                                           std::string_view cause, std::string_view sqlstate) {
  if (cause.empty()) {
    return std::string(original);
  }
  if (original.empty()) {
    return CleanupFailure(detail) + ": " + std::string(cause);
  }
  std::string merged(original);
  merged += " (and ";
  merged += CleanupFailure(detail);
  merged += ": ";
  merged += cause;
  merged += ")";
  if (sqlstate.empty()) {
    return merged;
  }
  merged += " (SQLSTATE ";
  merged += sqlstate;
  merged += ")";
  return merged;
}

inline FailureReport MergeTransactionFailure(const FailureReport& original, std::string_view detail,
                                             const FailureReport& cleanup,
                                             std::string_view merged_sqlstate) {
  FailureReport merged;
  merged.message =
      MergeTransactionFailure(original.message, detail, cleanup.message, merged_sqlstate);
  merged.sqlstate = std::string(TransactionFailureSqlstate(merged_sqlstate));
  return merged;
}

}
