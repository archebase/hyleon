#pragma once

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>

#include "duckdb.hpp"

namespace hyleon::common::failure {
using namespace ::duckdb;

namespace sqlstate {
constexpr std::string_view kFeatureNotSupported = "0A000";
constexpr std::string_view kConnectionFailure = "08006";
constexpr std::string_view kProtocolViolation = "08P01";
constexpr std::string_view kInvalidAuthorization = "28000";
constexpr std::string_view kInvalidPassword = "28P01";
constexpr std::string_view kStringDataRightTruncation = "22001";
constexpr std::string_view kNumericValueOutOfRange = "22003";
constexpr std::string_view kDatetimeFieldOverflow = "22008";
constexpr std::string_view kInvalidBinaryRepresentation = "22P03";
constexpr std::string_view kBadCopyFileFormat = "22P04";
constexpr std::string_view kInvalidTextRepresentation = "22P02";
constexpr std::string_view kDivisionByZero = "22012";
constexpr std::string_view kInvalidParameterValue = "22023";
constexpr std::string_view kSequenceLimitExceeded = "2200H";
constexpr std::string_view kIntegrityConstraintViolation = "23000";
constexpr std::string_view kNotNullViolation = "23502";
constexpr std::string_view kUniqueViolation = "23505";
constexpr std::string_view kForeignKeyViolation = "23503";
constexpr std::string_view kCheckViolation = "23514";
constexpr std::string_view kActiveSqlTransaction = "25001";
constexpr std::string_view kNoActiveSqlTransaction = "25P01";
constexpr std::string_view kReadOnlySqlTransaction = "25006";
constexpr std::string_view kInFailedSqlTransaction = "25P02";
constexpr std::string_view kDependentObjectsStillExist = "2BP01";
constexpr std::string_view kObjectNotInPrerequisiteState = "55000";
constexpr std::string_view kObjectInUse = "55006";
constexpr std::string_view kCannotChangeRuntimeParam = "55P02";
constexpr std::string_view kInvalidCursorName = "34000";
constexpr std::string_view kDuplicateCursor = "42P03";
constexpr std::string_view kDuplicateDatabase = "42P04";
constexpr std::string_view kDuplicateObject = "42710";
constexpr std::string_view kInvalidSqlStatementName = "26000";
constexpr std::string_view kDuplicatePreparedStatement = "42P05";
constexpr std::string_view kDuplicateSchema = "42P06";
constexpr std::string_view kSerializationFailure = "40001";
constexpr std::string_view kQueryCanceled = "57014";
constexpr std::string_view kSyntaxError = "42601";
constexpr std::string_view kInsufficientPrivilege = "42501";
constexpr std::string_view kUndefinedColumn = "42703";
constexpr std::string_view kAmbiguousColumn = "42702";
constexpr std::string_view kUndefinedFunction = "42883";
constexpr std::string_view kDatatypeMismatch = "42804";
constexpr std::string_view kUndefinedObject = "42704";
constexpr std::string_view kInvalidCatalogName = "3D000";
constexpr std::string_view kInvalidSchemaName = "3F000";
constexpr std::string_view kUndefinedTable = "42P01";
constexpr std::string_view kDuplicateTable = "42P07";
constexpr std::string_view kIndeterminateDatatype = "42P18";
constexpr std::string_view kWarning = "01000";
constexpr std::string_view kOutOfMemory = "53200";
constexpr std::string_view kSystemError = "58000";
constexpr std::string_view kIoError = "58030";
constexpr std::string_view kUndefinedFile = "58P01";
constexpr std::string_view kTooManyConnections = "53300";
constexpr std::string_view kProgramLimitExceeded = "54000";
constexpr std::string_view kInternalError = "XX000";
constexpr std::string_view kDataCorrupted = "XX001";
}

constexpr std::string_view kSeverityError = "ERROR";
constexpr std::string_view kSeverityNotice = "NOTICE";
constexpr std::string_view kSeverityWarning = "WARNING";
constexpr std::string_view kSeverityFatal = "FATAL";

inline constexpr std::string_view kNoResultMessage = "the query engine returned no result";

inline constexpr std::string_view kAbortedTransactionMessage =
    "current transaction is aborted, commands ignored until end of transaction block";

struct FailureReport {
  std::string message;
  std::string sqlstate;
};

std::string_view SqlStateFor(duckdb::ExceptionType type, std::string_view message);

std::string_view SqlStateForMessage(std::string_view message);

enum class FailureGranularity : std::uint8_t { Row, Protocol, Process };
FailureGranularity GranularityFor(const std::exception& error);

bool IsFatalException(const std::exception& error,
                      FailureGranularity scope = FailureGranularity::Row) noexcept;

bool IsFatalException(const std::exception_ptr& error,
                      FailureGranularity scope = FailureGranularity::Row) noexcept;

void RethrowIfFatal(const std::exception& error,
                    FailureGranularity scope = FailureGranularity::Row);

enum class FailureOutcome : std::uint8_t { NoResult, Error };

bool Failed(const duckdb::QueryResult* result);
bool Failed(const duckdb::PreparedStatement* statement);

FailureOutcome OutcomeFor(const duckdb::QueryResult* result);
FailureOutcome OutcomeFor(const duckdb::PreparedStatement* statement);

FailureReport DescribeFailure(const duckdb::QueryResult& result,
                              std::string_view fallback_message = kNoResultMessage);

FailureReport DescribeFailure(const duckdb::QueryResult* result,
                              std::string_view fallback_message = kNoResultMessage);

FailureReport DescribeFailure(duckdb::PreparedStatement* statement,
                              std::string_view fallback_message = kNoResultMessage);

FailureReport DescribeFailure(const duckdb::ErrorData& error,
                              std::string_view fallback_message = kNoResultMessage);

FailureReport DescribeFailure(const duckdb::ErrorData* error,
                              std::string_view fallback_message = kNoResultMessage);

FailureReport DescribeFailure(std::string_view fallback_message);

FailureReport DescribeFailure(const std::exception& error,
                              std::string_view fallback_message = kNoResultMessage);

FailureReport DescribeCaughtException(std::string_view fallback_message);

FailureReport DescribeCurrentException(std::string_view fallback_message);

}
