#pragma once

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>

#include "duckdb.hpp"

namespace hyleon::pgwire {

namespace sqlstate {
constexpr std::string_view FEATURE_NOT_SUPPORTED = "0A000";
constexpr std::string_view CONNECTION_FAILURE = "08006";
constexpr std::string_view PROTOCOL_VIOLATION = "08P01";
constexpr std::string_view INVALID_AUTHORIZATION = "28000";
constexpr std::string_view INVALID_PASSWORD = "28P01";
constexpr std::string_view STRING_DATA_RIGHT_TRUNCATION = "22001";
constexpr std::string_view NUMERIC_VALUE_OUT_OF_RANGE = "22003";
constexpr std::string_view DATETIME_FIELD_OVERFLOW = "22008";
constexpr std::string_view INVALID_BINARY_REPRESENTATION = "22P03";
constexpr std::string_view BAD_COPY_FILE_FORMAT = "22P04";
constexpr std::string_view INVALID_TEXT_REPRESENTATION = "22P02";
constexpr std::string_view DIVISION_BY_ZERO = "22012";
constexpr std::string_view INVALID_PARAMETER_VALUE = "22023";
constexpr std::string_view SEQUENCE_LIMIT_EXCEEDED = "2200H";
constexpr std::string_view INTEGRITY_CONSTRAINT_VIOLATION = "23000";
constexpr std::string_view NOT_NULL_VIOLATION = "23502";
constexpr std::string_view UNIQUE_VIOLATION = "23505";
constexpr std::string_view FOREIGN_KEY_VIOLATION = "23503";
constexpr std::string_view CHECK_VIOLATION = "23514";
constexpr std::string_view ACTIVE_SQL_TRANSACTION = "25001";
constexpr std::string_view NO_ACTIVE_SQL_TRANSACTION = "25P01";
constexpr std::string_view READ_ONLY_SQL_TRANSACTION = "25006";
constexpr std::string_view IN_FAILED_SQL_TRANSACTION = "25P02";
constexpr std::string_view DEPENDENT_OBJECTS_STILL_EXIST = "2BP01";
constexpr std::string_view OBJECT_NOT_IN_PREREQUISITE_STATE = "55000";
constexpr std::string_view OBJECT_IN_USE = "55006";
constexpr std::string_view CANNOT_CHANGE_RUNTIME_PARAM = "55P02";
constexpr std::string_view INVALID_CURSOR_NAME = "34000";
constexpr std::string_view DUPLICATE_CURSOR = "42P03";
constexpr std::string_view DUPLICATE_DATABASE = "42P04";
constexpr std::string_view DUPLICATE_OBJECT = "42710";
constexpr std::string_view INVALID_SQL_STATEMENT_NAME = "26000";
constexpr std::string_view DUPLICATE_PREPARED_STATEMENT = "42P05";
constexpr std::string_view DUPLICATE_SCHEMA = "42P06";
constexpr std::string_view SERIALIZATION_FAILURE = "40001";
constexpr std::string_view QUERY_CANCELED = "57014";
constexpr std::string_view SYNTAX_ERROR = "42601";
constexpr std::string_view INSUFFICIENT_PRIVILEGE = "42501";
constexpr std::string_view UNDEFINED_COLUMN = "42703";
constexpr std::string_view AMBIGUOUS_COLUMN = "42702";
constexpr std::string_view UNDEFINED_FUNCTION = "42883";
constexpr std::string_view DATATYPE_MISMATCH = "42804";
constexpr std::string_view UNDEFINED_OBJECT = "42704";
constexpr std::string_view INVALID_CATALOG_NAME = "3D000";
constexpr std::string_view INVALID_SCHEMA_NAME = "3F000";
constexpr std::string_view UNDEFINED_TABLE = "42P01";
constexpr std::string_view DUPLICATE_TABLE = "42P07";
constexpr std::string_view INDETERMINATE_DATATYPE = "42P18";
constexpr std::string_view WARNING = "01000";
constexpr std::string_view OUT_OF_MEMORY = "53200";
constexpr std::string_view SYSTEM_ERROR = "58000";
constexpr std::string_view IO_ERROR = "58030";
constexpr std::string_view UNDEFINED_FILE = "58P01";
constexpr std::string_view TOO_MANY_CONNECTIONS = "53300";
constexpr std::string_view PROGRAM_LIMIT_EXCEEDED = "54000";
constexpr std::string_view INTERNAL_ERROR = "XX000";
constexpr std::string_view DATA_CORRUPTED = "XX001";
}

constexpr std::string_view SEVERITY_ERROR = "ERROR";
constexpr std::string_view SEVERITY_NOTICE = "NOTICE";
constexpr std::string_view SEVERITY_WARNING = "WARNING";
constexpr std::string_view SEVERITY_FATAL = "FATAL";

inline constexpr std::string_view NO_RESULT_MESSAGE = "the query engine returned no result";

inline constexpr std::string_view ABORTED_TRANSACTION_MESSAGE =
    "current transaction is aborted, commands ignored until end of transaction block";

struct FailureReport {
  std::string message;
  std::string sqlstate;
};

struct CopyError;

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

enum class FailureOutcome : std::uint8_t { kNoResult, kError };

bool Failed(const duckdb::QueryResult* result);
bool Failed(const duckdb::PreparedStatement* statement);

FailureOutcome OutcomeFor(const duckdb::QueryResult* result);
FailureOutcome OutcomeFor(const duckdb::PreparedStatement* statement);

FailureReport DescribeFailure(const duckdb::QueryResult& result,
                              std::string_view fallback_message = NO_RESULT_MESSAGE);

FailureReport DescribeFailure(const duckdb::QueryResult* result,
                              std::string_view fallback_message = NO_RESULT_MESSAGE);

FailureReport DescribeFailure(duckdb::PreparedStatement* statement,
                              std::string_view fallback_message = NO_RESULT_MESSAGE);

FailureReport DescribeFailure(const duckdb::ErrorData& error,
                              std::string_view fallback_message = NO_RESULT_MESSAGE);

FailureReport DescribeFailure(const duckdb::ErrorData* error,
                              std::string_view fallback_message = NO_RESULT_MESSAGE);

FailureReport DescribeFailure(std::string_view fallback_message);

FailureReport DescribeFailure(const std::exception& error,
                              std::string_view fallback_message = NO_RESULT_MESSAGE);

FailureReport DescribeCaughtException(std::string_view fallback_message);

FailureReport DescribeCurrentException(std::string_view fallback_message);

void ReportFailure(const FailureReport& report, CopyError& error);

}
