#include "pgwire/errors.hpp"

#include "pgwire/numeric_text.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <duckdb/common/error_data.hpp>
#include <duckdb/main/prepared_statement.hpp>
#include <duckdb/main/query_result.hpp>
#include <exception>
#include <initializer_list>
#include <new>
#include <optional>
#include <string>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "pgwire/copy.hpp"

namespace hyleon::pgwire {

namespace {

constexpr std::string_view kMessageTypeSeparator = " Error: ";

bool ContainsAny(std::string_view haystack, std::initializer_list<std::string_view> needles) {
  return std::ranges::any_of(needles, [haystack](std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
  });
}

duckdb::ExceptionType ExceptionTypeOfMessage(std::string_view message) {
  const auto separator = message.find(kMessageTypeSeparator);
  if (separator == std::string_view::npos) {
    return duckdb::ExceptionType::INVALID;
  }
  const std::string_view prefix = message.substr(0, separator);
  if (prefix == "Transaction") {
    return duckdb::ExceptionType::TRANSACTION;
  }
  if (prefix == "Unknown") {
    return duckdb::ExceptionType::NETWORK;
  }
  return duckdb::Exception::StringToExceptionType(std::string(prefix));
}

std::string_view CatalogSqlState(std::string_view message) {
  if (ContainsAny(message, {"Schema with name"}) && ContainsAny(message, {"does not exist"})) {
    return sqlstate::INVALID_SCHEMA_NAME;
  }
  if (ContainsAny(message, {"Catalog with name"}) && ContainsAny(message, {"does not exist"})) {
    return sqlstate::INVALID_CATALOG_NAME;
  }
  if (ContainsAny(message, {"Schema with name"}) && ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_SCHEMA;
  }
  if (ContainsAny(message, {"Database with name", "Catalog with name"}) &&
      ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_DATABASE;
  }
  if (ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_TABLE;
  }
  if (ContainsAny(message, {"Setting with name"})) {
    return sqlstate::UNDEFINED_OBJECT;
  }
  if (ContainsAny(message, {"partially purged"})) {
    return sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE;
  }
  if (ContainsAny(message, {"Index with name", "Index "}) &&
      ContainsAny(message, {"does not exist", "not found"})) {
    return sqlstate::UNDEFINED_OBJECT;
  }
  if (ContainsAny(message, {"Pragma Function with name", "Scalar Function with name",
                            "Aggregate Function with name", "Table Function with name",
                            "Function with name"})) {
    return sqlstate::UNDEFINED_FUNCTION;
  }
  return sqlstate::UNDEFINED_TABLE;
}

std::string_view BinderSqlState(std::string_view message) {
  if (ContainsAny(message, {"Catalog "}) && ContainsAny(message, {"does not exist"})) {
    return sqlstate::INVALID_CATALOG_NAME;
  }
  if (ContainsAny(message, {"No function matches", "Function with name"})) {
    return sqlstate::UNDEFINED_FUNCTION;
  }
  if (ContainsAny(message, {"Prepared statement"})) {
    return sqlstate::INVALID_SQL_STATEMENT_NAME;
  }
  if (ContainsAny(message, {"Referenced column"}) ||
      (ContainsAny(message, {"Column "}) &&
       ContainsAny(message, {"not found", "does not exist"}))) {
    return sqlstate::UNDEFINED_COLUMN;
  }
  if (ContainsAny(message, {"Ambiguous reference to column"})) {
    return sqlstate::AMBIGUOUS_COLUMN;
  }
  return sqlstate::DATATYPE_MISMATCH;
}

std::string_view ConstraintSqlState(std::string_view message) {
  if (ContainsAny(message, {"Duplicate key", "duplicate key", "UNIQUE", "unique constraint"})) {
    return sqlstate::UNIQUE_VIOLATION;
  }
  if (ContainsAny(message,
                  {"NOT NULL constraint failed", "NULL result in a non-nullable column"})) {
    return sqlstate::NOT_NULL_VIOLATION;
  }
  if (ContainsAny(message, {"Violates foreign key constraint"})) {
    return sqlstate::FOREIGN_KEY_VIOLATION;
  }
  if (ContainsAny(message, {"CHECK constraint failed on table"})) {
    return sqlstate::CHECK_VIOLATION;
  }
  return sqlstate::INTEGRITY_CONSTRAINT_VIOLATION;
}

std::string_view TransactionSqlState(std::string_view message) {
  if (ContainsAny(message, {"cannot start a transaction within a transaction"})) {
    return sqlstate::ACTIVE_SQL_TRANSACTION;
  }
  if (ContainsAny(message, {"no transaction is active"})) {
    return sqlstate::NO_ACTIVE_SQL_TRANSACTION;
  }
  if (ContainsAny(message, {"Cross-dataset transaction conflict", "Writer fenced",
                            "conflict: retry the transaction", "(40001)"})) {
    return sqlstate::SERIALIZATION_FAILURE;
  }
  if (ContainsAny(message, {"aborted", "failed", "rolled back"})) {
    return sqlstate::IN_FAILED_SQL_TRANSACTION;
  }
  return sqlstate::INVALID_PARAMETER_VALUE;
}

std::string_view SequenceSqlState(std::string_view message) {
  if (ContainsAny(message, {"nextval: reached"})) {
    return sqlstate::SEQUENCE_LIMIT_EXCEEDED;
  }
  if (ContainsAny(message, {"currval: sequence is not yet defined"})) {
    return sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE;
  }
  if (ContainsAny(message, {"setval: value"})) {
    return sqlstate::NUMERIC_VALUE_OUT_OF_RANGE;
  }
  return sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE;
}

std::string_view IoSqlState(std::string_view message) {
  if (ContainsAny(message, {"Cannot open file"}) &&
      ContainsAny(message, {"No such file or directory"})) {
    return sqlstate::UNDEFINED_FILE;
  }
  return sqlstate::IO_ERROR;
}

}

std::optional<std::string_view> MetadataSqlState(std::string_view message) {
  if (ContainsAny(message, {"holds a value that is not an integer", "invalid input syntax"})) {
    return sqlstate::INVALID_TEXT_REPRESENTATION;
  }
  if (ContainsAny(message, {"out of range"})) {
    return sqlstate::NUMERIC_VALUE_OUT_OF_RANGE;
  }
  if (ContainsAny(message, {"duplicate key value violates unique constraint",
                            "violates unique constraint", "violates primary key constraint"})) {
    return sqlstate::UNIQUE_VIOLATION;
  }
  if (ContainsAny(message,
                  {"violates foreign key constraint", "Violates foreign key constraint"})) {
    return sqlstate::FOREIGN_KEY_VIOLATION;
  }
  if (ContainsAny(message, {"violates check constraint", "CHECK constraint failed",
                            "Violates check constraint"})) {
    return sqlstate::CHECK_VIOLATION;
  }
  if (ContainsAny(message, {"No such file or directory"})) {
    return sqlstate::UNDEFINED_FILE;
  }
  if (ContainsAny(message, {"could not connect", "failed: Connection refused",
                            "failed: No route to host", "failed: Connection timed out",
                            "no pg_hba.conf entry", "server closed the connection unexpectedly",
                            "the database system is starting up"})) {
    return sqlstate::SYSTEM_ERROR;
  }
  if (ContainsAny(message, {"schema version", "no migration"}) ||
      ContainsAny(message, {"cannot bring forward"})) {
    return sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE;
  }
  if (ContainsAny(message, {"cannot commit the metadata transaction"})) {
    return sqlstate::SERIALIZATION_FAILURE;
  }
  if (ContainsAny(message, {"current transaction is aborted"})) {
    return sqlstate::IN_FAILED_SQL_TRANSACTION;
  }
  if (ContainsAny(message, {"schema with name"}) && ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_SCHEMA;
  }
  if (ContainsAny(message, {"catalog with name"}) && ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_DATABASE;
  }
  if (ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_OBJECT;
  }
  if (ContainsAny(message, {"does not exist"})) {
    return sqlstate::UNDEFINED_OBJECT;
  }
  return std::nullopt;
}

std::optional<std::string_view> MessageOverrideSqlState(std::string_view message) {
  if (ContainsAny(message, {"cannot drop role", "cannot drop the role"})) {
    return sqlstate::DEPENDENT_OBJECTS_STILL_EXIST;
  }
  if (ContainsAny(message, {"would create a membership cycle", "membership cycle"})) {
    return sqlstate::DEPENDENT_OBJECTS_STILL_EXIST;
  }
  if (ContainsAny(message, {"role \"", "Role \"", "role with name", "Role with name"}) &&
      ContainsAny(message, {"already exists"})) {
    return sqlstate::DUPLICATE_OBJECT;
  }
  if (ContainsAny(message, {"cannot extract elements from a scalar or object"})) {
    return sqlstate::INVALID_PARAMETER_VALUE;
  }
  if (ContainsAny(message, {"read only", "read-only"})) {
    return sqlstate::READ_ONLY_SQL_TRANSACTION;
  }
  if (ContainsAny(message, {"unrecognized configuration parameter"})) {
    return sqlstate::UNDEFINED_OBJECT;
  }
  return std::nullopt;
}

bool IsDatetimeOverflow(std::string_view message) {
  return ContainsAny(
      message,
      {"interval value is out of range", "AGO interval value is out of range", "Date out of range",
       "date field value out of range", "timestamp field value out of range",
       "time field value out of range", "Date and time not in timestamp range"});
}

struct WidthBudget {
  int integer_digits;
  int fractional_digits;
  std::string_view max_magnitude;
  std::string_view min_magnitude;
};

std::optional<WidthBudget> TargetWidthBudget(std::string_view message) {
  if (!message.empty() && message.back() == '\n') {
    message.remove_suffix(1);
  }
  const auto type_token = [&message](std::string_view token) {
    const auto at = message.find(token);
    if (at == std::string_view::npos) {
      return false;
    }
    const auto after = at + token.size();
    if (after == message.size()) {
      return true;
    }
    return !IsDecimalDigit(message[after]);
  };
  if (type_token("INT8")) {
    return WidthBudget{3, 0, "127", "128"};
  }
  if (type_token("INT16")) {
    return WidthBudget{5, 0, "32767", "32768"};
  }
  if (type_token("INT32")) {
    return WidthBudget{10, 0, "2147483647", "2147483648"};
  }
  if (type_token("INT64")) {
    return WidthBudget{19, 0, "9223372036854775807", "9223372036854775808"};
  }
  constexpr std::string_view kDecimal = "DECIMAL(";
  const auto decimal_at = message.find(kDecimal);
  if (decimal_at == std::string_view::npos) {
    return std::nullopt;
  }
  const auto closing = message.find(')', decimal_at + kDecimal.size());
  if (closing == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view spec =
      message.substr(decimal_at + kDecimal.size(), closing - decimal_at - kDecimal.size());
  const auto comma = spec.find(',');
  if (comma == std::string_view::npos) {
    return std::nullopt;
  }
  const auto parse = [](std::string_view text) -> std::optional<int> {
    int32_t parsed = 0;
    if (!ParseDecimalInteger(text, parsed)) {
      return std::nullopt;
    }
    return static_cast<int>(parsed);
  };
  const auto width = parse(spec.substr(0, comma));
  const auto scale = parse(spec.substr(comma + 1));
  if (!width.has_value() || !scale.has_value()) {
    return std::nullopt;
  }
  return WidthBudget{*width - *scale, *scale, {}, {}};
}

bool OverflowsNumericTarget(std::string_view message) {
  const auto budget = TargetWidthBudget(message);
  if (!budget.has_value()) {
    return false;
  }
  constexpr std::string_view kPrefix = "Could not convert string ";
  const auto prefix_at = message.rfind(kPrefix);
  if (prefix_at == std::string_view::npos) {
    return false;
  }
  const std::string_view rest = message.substr(prefix_at + kPrefix.size());
  const auto open = rest.find_first_of("'\"");
  if (open == std::string_view::npos) {
    return false;
  }
  const char quote = rest[open];
  const auto close = rest.find(quote, open + 1);
  if (close == std::string_view::npos) {
    return false;
  }
  std::string_view literal = rest.substr(open + 1, close - open - 1);
  if (literal.find_first_of("eE") != std::string_view::npos) {
    return false;
  }
  int sign = 1;
  if (!literal.empty() && (literal.front() == '-' || literal.front() == '+')) {
    sign = literal.front() == '-' ? -1 : 1;
    literal.remove_prefix(1);
  }
  std::string_view integer_part = literal;
  std::string_view fractional_part;
  const auto dot = literal.find('.');
  if (dot != std::string_view::npos) {
    integer_part = literal.substr(0, dot);
    fractional_part = literal.substr(dot + 1);
  }
  if (!IsDecimalDigits(integer_part) || !IsDecimalDigits(fractional_part)) {
    return false;
  }
  while (!integer_part.empty() && integer_part.front() == '0') {
    integer_part.remove_prefix(1);
  }
  if (static_cast<int>(integer_part.size()) > budget->integer_digits) {
    return true;
  }
  const std::string_view bound = sign < 0 ? budget->min_magnitude : budget->max_magnitude;
  if (!bound.empty() && integer_part.size() == bound.size() && integer_part.compare(bound) > 0) {
    return true;
  }
  while (fractional_part.size() > 1 && fractional_part.back() == '0') {
    fractional_part.remove_suffix(1);
  }
  return static_cast<int>(fractional_part.size()) > budget->fractional_digits;
}

bool IsValueOutOfRange(std::string_view message) {
  if (IsDatetimeOverflow(message)) {
    return false;
  }
  if (OverflowsNumericTarget(message)) {
    return true;
  }
  return ContainsAny(message, {"value is out of range", "out of range for the destination type",
                               "Out of range Error:", "Overflow in", "Could not cast value"});
}

bool IsRightTruncation(std::string_view message) {
  return ContainsAny(message, {"is too long to fit"});
}

std::string_view DataExceptionSqlState(std::string_view message) {
  if (IsDatetimeOverflow(message)) {
    return sqlstate::DATETIME_FIELD_OVERFLOW;
  }
  if (IsRightTruncation(message)) {
    return sqlstate::STRING_DATA_RIGHT_TRUNCATION;
  }
  if (IsValueOutOfRange(message)) {
    return sqlstate::NUMERIC_VALUE_OUT_OF_RANGE;
  }
  if (ContainsAny(message, {"Division by zero", "division by zero"})) {
    return sqlstate::DIVISION_BY_ZERO;
  }
  return sqlstate::INVALID_TEXT_REPRESENTATION;
}

std::string_view ExpressionSqlState(std::string_view message) {
  if (IsDatetimeOverflow(message) || IsRightTruncation(message) || IsValueOutOfRange(message)) {
    return DataExceptionSqlState(message);
  }
  return sqlstate::SYSTEM_ERROR;
}

std::string_view StatisticsSqlState(std::string_view message) {
  if (ContainsAny(message, {"column"})) {
    return sqlstate::UNDEFINED_COLUMN;
  }
  return sqlstate::SYSTEM_ERROR;
}

struct SqlStateRule {
  duckdb::ExceptionType type;
  std::string_view (*classify)(std::string_view message);
  std::string_view fixed;
};

constexpr std::array<SqlStateRule, 45> kSqlStateRules = {{
    {duckdb::ExceptionType::INVALID, nullptr, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::OUT_OF_RANGE, DataExceptionSqlState, {}},
    {duckdb::ExceptionType::CONVERSION, DataExceptionSqlState, {}},
    {duckdb::ExceptionType::UNKNOWN_TYPE, nullptr, sqlstate::DATATYPE_MISMATCH},
    {duckdb::ExceptionType::DECIMAL, nullptr, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::MISMATCH_TYPE, nullptr, sqlstate::DATATYPE_MISMATCH},
    {duckdb::ExceptionType::DIVIDE_BY_ZERO, DataExceptionSqlState, {}},
    {duckdb::ExceptionType::OBJECT_SIZE, nullptr, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::INVALID_TYPE, DataExceptionSqlState, {}},
    {duckdb::ExceptionType::SERIALIZATION, nullptr, sqlstate::SERIALIZATION_FAILURE},
    {duckdb::ExceptionType::TRANSACTION, TransactionSqlState, {}},
    {duckdb::ExceptionType::NOT_IMPLEMENTED, nullptr, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::EXPRESSION, ExpressionSqlState, {}},
    {duckdb::ExceptionType::CATALOG, CatalogSqlState, {}},
    {duckdb::ExceptionType::PARSER, nullptr, sqlstate::SYNTAX_ERROR},
    {duckdb::ExceptionType::PLANNER, nullptr, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::SCHEDULER, nullptr, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::EXECUTOR, nullptr, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::CONSTRAINT, ConstraintSqlState, {}},
    {duckdb::ExceptionType::INDEX, nullptr, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::STAT, StatisticsSqlState, {}},
    {duckdb::ExceptionType::CONNECTION, nullptr, sqlstate::CONNECTION_FAILURE},
    {duckdb::ExceptionType::SYNTAX, nullptr, sqlstate::SYNTAX_ERROR},
    {duckdb::ExceptionType::SETTINGS, nullptr, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::BINDER, BinderSqlState, {}},
    {duckdb::ExceptionType::NETWORK, nullptr, sqlstate::IO_ERROR},
    {duckdb::ExceptionType::OPTIMIZER, nullptr, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::NULL_POINTER, nullptr, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::IO, IoSqlState, {}},
    {duckdb::ExceptionType::INTERRUPT, nullptr, sqlstate::QUERY_CANCELED},
    {duckdb::ExceptionType::FATAL, nullptr, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::INTERNAL, nullptr, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::INVALID_INPUT, DataExceptionSqlState, {}},
    {duckdb::ExceptionType::OUT_OF_MEMORY, nullptr, sqlstate::OUT_OF_MEMORY},
    {duckdb::ExceptionType::PERMISSION, nullptr, sqlstate::INSUFFICIENT_PRIVILEGE},
    {duckdb::ExceptionType::PARAMETER_NOT_RESOLVED, nullptr, sqlstate::INDETERMINATE_DATATYPE},
    {duckdb::ExceptionType::PARAMETER_NOT_ALLOWED, nullptr, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::DEPENDENCY, nullptr, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::HTTP, nullptr, sqlstate::IO_ERROR},
    {duckdb::ExceptionType::MISSING_EXTENSION, nullptr, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::AUTOLOAD, nullptr, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::SEQUENCE, SequenceSqlState, {}},
    {duckdb::ExceptionType::INVALID_CONFIGURATION, nullptr, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::DATA_CORRUPTION, nullptr, sqlstate::DATA_CORRUPTED},
    {duckdb::ExceptionType::RESOURCE_IN_USE, nullptr, sqlstate::OBJECT_IN_USE},
}};

constexpr std::size_t kLastExceptionTypeIndex =
    static_cast<std::size_t>(duckdb::ExceptionType::RESOURCE_IN_USE);
static_assert(kLastExceptionTypeIndex + 1 == 45,
              "duckdb::ExceptionType grew past the rule table; add a rule for the new value");
static_assert(kSqlStateRules.size() == kLastExceptionTypeIndex + 1,
              "every duckdb::ExceptionType needs exactly one SqlStateRule");

std::string_view SqlStateFor(duckdb::ExceptionType type, std::string_view message) {
  const auto override = MessageOverrideSqlState(message);
  if (override.has_value()) {
    return *override;
  }
  if (type == duckdb::ExceptionType::INVALID) {
    const auto metadata_state = MetadataSqlState(message);
    if (metadata_state.has_value()) {
      return *metadata_state;
    }
  }
  const auto* const rule = std::ranges::find(kSqlStateRules, type, &SqlStateRule::type);
  if (rule == kSqlStateRules.end()) {
    return sqlstate::INTERNAL_ERROR;
  }
  return rule->classify != nullptr ? rule->classify(message) : rule->fixed;
}

std::string_view SqlStateForMessage(std::string_view message) {
  const auto type = ExceptionTypeOfMessage(message);
  return SqlStateFor(type, message);
}

bool Failed(const duckdb::QueryResult* result) {
  return result == nullptr || result->HasError();
}

bool Failed(const duckdb::PreparedStatement* statement) {
  return statement == nullptr || statement->HasError();
}

FailureOutcome OutcomeFor(const duckdb::QueryResult* result) {
  return result == nullptr ? FailureOutcome::kNoResult : FailureOutcome::kError;
}

FailureOutcome OutcomeFor(const duckdb::PreparedStatement* statement) {
  return statement == nullptr ? FailureOutcome::kNoResult : FailureOutcome::kError;
}

FailureReport DescribeFailure(const duckdb::QueryResult& result,
                              std::string_view fallback_message) {
  return DescribeFailure(&result.GetErrorObject(), fallback_message);
}

FailureReport DescribeFailure(const duckdb::QueryResult* result,
                              std::string_view fallback_message) {
  if (result == nullptr) {
    return DescribeFailure(fallback_message);
  }
  return DescribeFailure(*result, fallback_message);
}

FailureReport DescribeFailure(const duckdb::ErrorData* error, std::string_view fallback_message) {
  if (error == nullptr) {
    return DescribeFailure(fallback_message);
  }
  const std::string& message = error->Message();
  return {message, std::string(SqlStateFor(error->Type(), message))};
}

FailureReport DescribeFailure(const duckdb::ErrorData& error, std::string_view fallback_message) {
  return DescribeFailure(&error, fallback_message);
}

FailureReport DescribeFailure(std::string_view fallback_message) {
  return {std::string(fallback_message), std::string(sqlstate::INTERNAL_ERROR)};
}

FailureReport DescribeFailure(duckdb::PreparedStatement* statement,
                              std::string_view fallback_message) {
  if (statement == nullptr) {
    return DescribeFailure(fallback_message);
  }
  return DescribeFailure(&statement->GetErrorObject(), fallback_message);
}

FailureGranularity GranularityFor(const std::exception& error) {
  if (dynamic_cast<const duckdb::InterruptException*>(&error) != nullptr ||
      dynamic_cast<const duckdb::InvalidInputException*>(&error) != nullptr ||
      dynamic_cast<const duckdb::OutOfMemoryException*>(&error) != nullptr ||
      dynamic_cast<const duckdb::FatalException*>(&error) != nullptr ||
      dynamic_cast<const std::bad_alloc*>(&error) != nullptr) {
    return FailureGranularity::Row;
  }
  if (dynamic_cast<const duckdb::InternalException*>(&error) != nullptr) {
    return FailureGranularity::Process;
  }
  if (dynamic_cast<const duckdb::IOException*>(&error) != nullptr) {
    return FailureGranularity::Protocol;
  }
  return FailureGranularity::Row;
}

bool IsFatalException(const std::exception& error, FailureGranularity scope) noexcept {
  if (dynamic_cast<const duckdb::InterruptException*>(&error) != nullptr ||
      dynamic_cast<const duckdb::InternalException*>(&error) != nullptr ||
      dynamic_cast<const duckdb::OutOfMemoryException*>(&error) != nullptr ||
      dynamic_cast<const duckdb::FatalException*>(&error) != nullptr ||
      dynamic_cast<const std::bad_alloc*>(&error) != nullptr) {
    return true;
  }
  if (scope == FailureGranularity::Row) {
    return false;
  }
  return dynamic_cast<const duckdb::IOException*>(&error) != nullptr;
}

bool IsFatalException(const std::exception_ptr& error, FailureGranularity scope) noexcept {
  if (error == nullptr) {
    return false;
  }
  try {
    std::rethrow_exception(error);
  } catch (const std::exception& caught) {
    return IsFatalException(caught, scope);
  } catch (...) {
    return false;
  }
}

void RethrowIfFatal(const std::exception& error, FailureGranularity scope) {
  if (IsFatalException(error, scope)) {
    std::rethrow_exception(std::current_exception());
  }
}

FailureReport DescribeFailure(const std::exception& error, std::string_view fallback_message) {
  if (IsFatalException(error, FailureGranularity::Protocol)) {
    const duckdb::ErrorData fatal_data(error);
    const std::string_view what = fatal_data.Message();
    if (what.empty()) {
      return DescribeFailure(fallback_message);
    }
    return {std::string(what), std::string(SqlStateFor(fatal_data.Type(), what))};
  }
  const std::string_view what = error.what();
  if (what.empty()) {
    return DescribeFailure(fallback_message);
  }
  const duckdb::ErrorData data(error);
  if (data.Type() == duckdb::ExceptionType::INVALID) {
    return {std::string(what), std::string(SqlStateForMessage(what))};
  }
  return DescribeFailure(data, fallback_message);
}

FailureReport DescribeCaughtException(std::string_view fallback_message) {
  try {
    throw;
  } catch (const std::exception& error) {
    return DescribeFailure(error, fallback_message);
  } catch (...) {
    return DescribeFailure(fallback_message);
  }
}

FailureReport DescribeCurrentException(std::string_view fallback_message) {
  return DescribeCaughtException(fallback_message);
}

void ReportFailure(const FailureReport& report, CopyError& error) {
  error.message.assign(report.message);
  error.sqlstate.assign(report.sqlstate);
}

}
