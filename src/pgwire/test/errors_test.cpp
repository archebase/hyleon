#include "pgwire/errors.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "catch.hpp"
#include "duckdb/common/exception.hpp"

using hyleon::pgwire::DescribeCaughtException;
using hyleon::pgwire::DescribeCurrentException;
using hyleon::pgwire::DescribeFailure;
using hyleon::pgwire::SqlStateFor;
using hyleon::pgwire::SqlStateForMessage;
namespace sqlstate = hyleon::pgwire::sqlstate;

TEST_CASE("a read only catalog refuses a write with its own class", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PERMISSION,
                       "Cannot execute INSERT: the Lance catalog is attached read only") ==
           sqlstate::READ_ONLY_SQL_TRANSACTION));
  REQUIRE(
      (SqlStateFor(duckdb::ExceptionType::NOT_IMPLEMENTED,
                   "Cannot change the tables of catalog \"roam\": it is registered read only") ==
       sqlstate::READ_ONLY_SQL_TRANSACTION));
  REQUIRE((SqlStateForMessage("Permission Error: Cannot execute ALTER TABLE: the Lance catalog is "
                              "attached read only") == sqlstate::READ_ONLY_SQL_TRANSACTION));
}

TEST_CASE("a permission refusal stays a privilege problem", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PERMISSION, "Cannot update a view") ==
           sqlstate::INSUFFICIENT_PRIVILEGE));
  REQUIRE((SqlStateForMessage("Permission Error: Cannot update a view") ==
           sqlstate::INSUFFICIENT_PRIVILEGE));
}

TEST_CASE("a capability the catalog does not have is unsupported", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::NOT_IMPLEMENTED,
                       "Cannot rename a table of this catalog: it is a directory namespace") ==
           sqlstate::FEATURE_NOT_SUPPORTED));
}

TEST_CASE("a lost compare and swap is retryable", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::SERIALIZATION,
                       "Table t was changed concurrently: the version this statement read is not "
                       "the one the registry now holds") == sqlstate::SERIALIZATION_FAILURE));
}

TEST_CASE("every exception type keeps its sqlstate when only the message is known",
          "[pgwire_errors]") {
  const std::array<duckdb::ExceptionType, 45> kExceptionTypes = {{
      duckdb::ExceptionType::INVALID,
      duckdb::ExceptionType::OUT_OF_RANGE,
      duckdb::ExceptionType::CONVERSION,
      duckdb::ExceptionType::UNKNOWN_TYPE,
      duckdb::ExceptionType::DECIMAL,
      duckdb::ExceptionType::MISMATCH_TYPE,
      duckdb::ExceptionType::DIVIDE_BY_ZERO,
      duckdb::ExceptionType::OBJECT_SIZE,
      duckdb::ExceptionType::INVALID_TYPE,
      duckdb::ExceptionType::SERIALIZATION,
      duckdb::ExceptionType::TRANSACTION,
      duckdb::ExceptionType::NOT_IMPLEMENTED,
      duckdb::ExceptionType::EXPRESSION,
      duckdb::ExceptionType::CATALOG,
      duckdb::ExceptionType::PARSER,
      duckdb::ExceptionType::PLANNER,
      duckdb::ExceptionType::SCHEDULER,
      duckdb::ExceptionType::EXECUTOR,
      duckdb::ExceptionType::CONSTRAINT,
      duckdb::ExceptionType::INDEX,
      duckdb::ExceptionType::STAT,
      duckdb::ExceptionType::CONNECTION,
      duckdb::ExceptionType::SYNTAX,
      duckdb::ExceptionType::SETTINGS,
      duckdb::ExceptionType::BINDER,
      duckdb::ExceptionType::NETWORK,
      duckdb::ExceptionType::OPTIMIZER,
      duckdb::ExceptionType::NULL_POINTER,
      duckdb::ExceptionType::IO,
      duckdb::ExceptionType::INTERRUPT,
      duckdb::ExceptionType::FATAL,
      duckdb::ExceptionType::INTERNAL,
      duckdb::ExceptionType::INVALID_INPUT,
      duckdb::ExceptionType::OUT_OF_MEMORY,
      duckdb::ExceptionType::PERMISSION,
      duckdb::ExceptionType::PARAMETER_NOT_RESOLVED,
      duckdb::ExceptionType::PARAMETER_NOT_ALLOWED,
      duckdb::ExceptionType::DEPENDENCY,
      duckdb::ExceptionType::HTTP,
      duckdb::ExceptionType::MISSING_EXTENSION,
      duckdb::ExceptionType::AUTOLOAD,
      duckdb::ExceptionType::SEQUENCE,
      duckdb::ExceptionType::INVALID_CONFIGURATION,
      duckdb::ExceptionType::DATA_CORRUPTION,
      duckdb::ExceptionType::RESOURCE_IN_USE,
  }};
  for (const auto type : kExceptionTypes) {
    const std::string message = duckdb::Exception::ExceptionTypeToString(type) + " Error: detail";
    INFO(message);
    REQUIRE((SqlStateForMessage(message) == SqlStateFor(type, "detail")));
  }
}

TEST_CASE("a message that carries the duckdb class keeps its class", "[pgwire_errors]") {
  REQUIRE(
      (SqlStateForMessage("Serialization Error: Table t was analyzed concurrently: the snapshot "
                          "this statement read is not the one the registry now holds; run "
                          "ANALYZE TABLE again") == sqlstate::SERIALIZATION_FAILURE));
  REQUIRE(
      (SqlStateForMessage("Serialization Error: Table t was changed concurrently: the version "
                          "this statement read is not the one the registry now holds; run "
                          "ALTER TABLE ... RENAME TO again") == sqlstate::SERIALIZATION_FAILURE));
  REQUIRE(
      (SqlStateForMessage("Mismatch Type Error: Type VARCHAR does not match with Type INTEGER") ==
       sqlstate::DATATYPE_MISMATCH));
  REQUIRE((SqlStateForMessage("Decimal Error: The scale of the decimal is out of range") ==
           sqlstate::INVALID_PARAMETER_VALUE));
  REQUIRE((SqlStateForMessage("Object Size Error: The object is too large") ==
           sqlstate::INVALID_PARAMETER_VALUE));
  REQUIRE((SqlStateForMessage("Invalid type Error: Cannot cast to an invalid type") ==
           sqlstate::INVALID_TEXT_REPRESENTATION));
  REQUIRE((SqlStateForMessage("Missing Extension Error: extension \"lance\" is not loaded") ==
           sqlstate::FEATURE_NOT_SUPPORTED));
  REQUIRE((SqlStateForMessage("Extension Autoloading Error: could not autoload extension") ==
           sqlstate::FEATURE_NOT_SUPPORTED));
  REQUIRE((SqlStateForMessage("Dependency Error: cannot drop the object another one depends on") ==
           sqlstate::FEATURE_NOT_SUPPORTED));
}

TEST_CASE("transaction and constraint messages agree with their typed counterparts",
          "[pgwire_errors]") {
  REQUIRE(
      (SqlStateForMessage("Transaction Error: cannot start a transaction within a transaction") ==
       sqlstate::ACTIVE_SQL_TRANSACTION));
  REQUIRE(
      (SqlStateForMessage("Transaction Error: cannot start a transaction within a transaction") ==
       SqlStateFor(duckdb::ExceptionType::TRANSACTION,
                   "cannot start a transaction within a transaction")));
  REQUIRE((SqlStateForMessage(
               "TransactionContext Error: current transaction is aborted, commands ignored until "
               "end of transaction block") == sqlstate::IN_FAILED_SQL_TRANSACTION));
  REQUIRE((SqlStateForMessage("Constraint Error: Violates UNIQUE constraint") ==
           sqlstate::UNIQUE_VIOLATION));
  REQUIRE((SqlStateForMessage("Constraint Error: Violates UNIQUE constraint") ==
           SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "Violates UNIQUE constraint")));
}

TEST_CASE("a constraint that is not unique is told apart from the generic one", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "NOT NULL constraint failed: t.label") ==
           sqlstate::NOT_NULL_VIOLATION));
  REQUIRE((SqlStateForMessage("Constraint Error: NOT NULL constraint failed: t.label") ==
           sqlstate::NOT_NULL_VIOLATION));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "NULL result in a non-nullable column") ==
           sqlstate::NOT_NULL_VIOLATION));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "the row conflicts with a check") ==
           sqlstate::INTEGRITY_CONSTRAINT_VIOLATION));
}

TEST_CASE("a catalog error keeps its sqlstate on both paths", "[pgwire_errors]") {
  struct SqlStateCase {
    const char* name;
    const char* message;
    std::optional<duckdb::ExceptionType> type;
    bool by_message;
    std::string_view expected;
  };
  const std::array<SqlStateCase, 20> kCases = {{
      {"duplicate schema", "Catalog Error: Schema with name \"s\" already exists!",
       duckdb::ExceptionType::CATALOG, true, sqlstate::DUPLICATE_SCHEMA},
      {"missing schema", "Catalog Error: Schema with name \"s\" does not exist!", std::nullopt,
       true, sqlstate::INVALID_SCHEMA_NAME},
      {"duplicate database", "Catalog Error: Database with name \"d\" already exists!",
       duckdb::ExceptionType::CATALOG, true, sqlstate::DUPLICATE_DATABASE},
      {"duplicate catalog alias", "Catalog Error: Catalog with name \"c\" already exists!",
       std::nullopt, true, sqlstate::DUPLICATE_DATABASE},
      {"missing catalog, typed", "Catalog with name c does not exist!",
       duckdb::ExceptionType::CATALOG, false, sqlstate::INVALID_CATALOG_NAME},
      {"missing catalog, binder message", "Binder Error: Catalog c does not exist!", std::nullopt,
       true, sqlstate::INVALID_CATALOG_NAME},
      {"missing column under a catalog error", "Referenced column \"x\" not found in FROM clause!",
       duckdb::ExceptionType::BINDER, false, sqlstate::UNDEFINED_COLUMN},
      {"duplicate table", "Catalog Error: Table with name \"t\" already exists!",
       duckdb::ExceptionType::CATALOG, true, sqlstate::DUPLICATE_TABLE},
      {"missing setting", "Catalog Error: Setting with name \"s\" does not exist",
       duckdb::ExceptionType::CATALOG, true, sqlstate::UNDEFINED_OBJECT},
      {"missing pragma function, typed",
       "Pragma Function with name missing does not exist, but a table function with the same name "
       "exists",
       duckdb::ExceptionType::CATALOG, false, sqlstate::UNDEFINED_FUNCTION},
      {"missing pragma function, message",
       "Catalog Error: Pragma Function with name missing does not exist, but a table function "
       "with the same name exists",
       std::nullopt, true, sqlstate::UNDEFINED_FUNCTION},
      {"missing scalar function",
       "Catalog Error: Scalar Function with name missing does not exist!", std::nullopt, true,
       sqlstate::UNDEFINED_FUNCTION},
      {"missing aggregate function",
       "Catalog Error: Aggregate Function with name missing does not exist!", std::nullopt, true,
       sqlstate::UNDEFINED_FUNCTION},
      {"missing table function", "Catalog Error: Table Function with name missing does not exist!",
       std::nullopt, true, sqlstate::UNDEFINED_FUNCTION},
      {"missing function, binder message",
       "Binder Error: Function with name \"missing\" does not exist!", std::nullopt, true,
       sqlstate::UNDEFINED_FUNCTION},
      {"missing function overload, message",
       "Binder Error: No function matches the given name and argument types 'missing(INTEGER)'. "
       "You might need to add explicit type casts.",
       std::nullopt, true, sqlstate::UNDEFINED_FUNCTION},
      {"missing function overload, typed",
       "No function matches the given name and argument types 'missing(INTEGER)'.",
       duckdb::ExceptionType::BINDER, false, sqlstate::UNDEFINED_FUNCTION},
      {"missing prepared statement", "Binder Error: Prepared statement s does not exist",
       duckdb::ExceptionType::BINDER, true, sqlstate::INVALID_SQL_STATEMENT_NAME},
      {"missing column on join", "Binder Error: Column \"c\" does not exist on left side of join!",
       duckdb::ExceptionType::BINDER, true, sqlstate::UNDEFINED_COLUMN},
      {"missing column in from clause",
       "Binder Error: Referenced column \"x\" not found in FROM clause!", std::nullopt, true,
       sqlstate::UNDEFINED_COLUMN},
  }};

  for (const auto& test_case : kCases) {
    INFO(test_case.name);
    if (test_case.type.has_value()) {
      REQUIRE((SqlStateFor(*test_case.type, test_case.message) == test_case.expected));
    }
    if (test_case.by_message) {
      REQUIRE((SqlStateForMessage(test_case.message) == test_case.expected));
    }
  }
}

TEST_CASE("a missing result is reported the same way from every entry", "[pgwire_errors]") {
  const duckdb::QueryResult* const no_result = nullptr;
  const hyleon::pgwire::FailureReport empty = DescribeFailure(no_result);
  REQUIRE((empty.message == hyleon::pgwire::NO_RESULT_MESSAGE));
  REQUIRE((empty.sqlstate == sqlstate::INTERNAL_ERROR));

  const hyleon::pgwire::FailureReport custom = DescribeFailure(no_result, "no row came back");
  REQUIRE((custom.message == "no row came back"));
  REQUIRE((custom.sqlstate == sqlstate::INTERNAL_ERROR));

  duckdb::PreparedStatement* const no_statement = nullptr;
  const hyleon::pgwire::FailureReport unprepared = DescribeFailure(no_statement);
  REQUIRE((unprepared.message == hyleon::pgwire::NO_RESULT_MESSAGE));
  REQUIRE((unprepared.sqlstate == sqlstate::INTERNAL_ERROR));

  const hyleon::pgwire::FailureReport unprepared_custom =
      DescribeFailure(no_statement, "nothing was prepared");
  REQUIRE((unprepared_custom.message == "nothing was prepared"));
  REQUIRE((unprepared_custom.sqlstate == sqlstate::INTERNAL_ERROR));

  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  const auto failed = connection.Query("SELECT * FROM missing_relation");
  REQUIRE((failed->HasError()));
  const hyleon::pgwire::FailureReport report = DescribeFailure(failed.get());
  REQUIRE((report.message == failed->GetErrorObject().Message()));
  REQUIRE((report.sqlstate == sqlstate::UNDEFINED_TABLE));

  const auto prepared = connection.Prepare("SELECT * FROM missing_relation");
  REQUIRE((prepared->HasError()));
  const hyleon::pgwire::FailureReport prepare_report = DescribeFailure(prepared.get());
  REQUIRE((prepare_report.message == prepared->GetErrorObject().Message()));
  REQUIRE((prepare_report.sqlstate == sqlstate::UNDEFINED_TABLE));

  const duckdb::ErrorData binder_error(duckdb::ExceptionType::BINDER,
                                       "Referenced column \"x\" not found in FROM clause!");
  const hyleon::pgwire::FailureReport from_error = DescribeFailure(binder_error);
  REQUIRE((from_error.message == binder_error.Message()));
  REQUIRE((from_error.sqlstate == sqlstate::UNDEFINED_COLUMN));
}

TEST_CASE("a failure without a class prefix keeps the class its error object carries",
          "[pgwire_errors]") {
  struct TypedCase {
    duckdb::ExceptionType type;
    const char* message;
    std::string_view expected;
  };
  const std::array<TypedCase, 5> kCases = {{
      {duckdb::ExceptionType::BINDER, "No column named v in the conflict target",
       sqlstate::DATATYPE_MISMATCH},
      {duckdb::ExceptionType::IO, "could not read the footer of the data file", sqlstate::IO_ERROR},
      {duckdb::ExceptionType::CONSTRAINT, "the row conflicts with an existing key",
       sqlstate::INTEGRITY_CONSTRAINT_VIOLATION},
      {duckdb::ExceptionType::SERIALIZATION, "the table changed under this statement",
       sqlstate::SERIALIZATION_FAILURE},
      {duckdb::ExceptionType::INTERRUPT, "the query was interrupted from another thread",
       sqlstate::QUERY_CANCELED},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.message);
    REQUIRE((SqlStateForMessage(test_case.message) == sqlstate::INTERNAL_ERROR));
    const duckdb::ErrorData error(test_case.type, test_case.message);
    REQUIRE((DescribeFailure(error).sqlstate == test_case.expected));
  }
}

TEST_CASE("an on conflict conflict target failure keeps its class through the rewrite",
          "[pgwire_errors]") {
  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  const auto created = connection.Query("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)");
  REQUIRE((!created->HasError()));

  const auto prepared =
      connection.Prepare("INSERT INTO t VALUES (1, 2) ON CONFLICT (v) DO NOTHING");
  REQUIRE((prepared->HasError()));
  const hyleon::pgwire::FailureReport report = DescribeFailure(&prepared->GetErrorObject());
  REQUIRE((report.message.find("conflict target are not referenced") != std::string::npos));
  REQUIRE((report.sqlstate == sqlstate::DATATYPE_MISMATCH));
  REQUIRE((SqlStateForMessage(report.message) == sqlstate::DATATYPE_MISMATCH));

  const std::string rewritten =
      "ON CONFLICT needs the conflict columns on a Lance table: write ON CONFLICT (id) DO "
      "UPDATE ... or ON CONFLICT (id) DO NOTHING, which the server runs as MERGE INTO";
  REQUIRE((SqlStateForMessage(rewritten) == sqlstate::INTERNAL_ERROR));
}

TEST_CASE("an error that is not a std::exception is reported with the fallback message",
          "[pgwire_errors]") {
  struct UndescribedThrown {};
  hyleon::pgwire::FailureReport described;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    described = DescribeCurrentException("the operation could not be described");
  }
  REQUIRE((described.message == "the operation could not be described"));
  REQUIRE((described.sqlstate == sqlstate::INTERNAL_ERROR));

  hyleon::pgwire::FailureReport named;
  try {
    throw 7;
  } catch (...) {
    named = DescribeCurrentException("a thrown integer");
  }
  REQUIRE((named.message == "a thrown integer"));
  REQUIRE((named.sqlstate == sqlstate::INTERNAL_ERROR));
}

TEST_CASE("a caught error keeps its text when the handler describes it", "[pgwire_errors]") {
  struct UndescribedThrown {};
  hyleon::pgwire::FailureReport described;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    described = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((described.message == "the caught operation has no description"));
  REQUIRE((described.sqlstate == sqlstate::INTERNAL_ERROR));

  hyleon::pgwire::FailureReport typed;
  try {
    throw duckdb::ConstraintException("Violates UNIQUE constraint: events.id");
  } catch (...) {
    typed = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((typed.message == "Constraint Error: Violates UNIQUE constraint: events.id"));
  REQUIRE((typed.sqlstate == sqlstate::UNIQUE_VIOLATION));

  hyleon::pgwire::FailureReport plain;
  try {
    throw std::runtime_error("the connection went away");
  } catch (...) {
    plain = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((plain.message == "the connection went away"));
  REQUIRE((plain.sqlstate == SqlStateForMessage("the connection went away")));
}

TEST_CASE("the two caught-error entries describe the same error the same way", "[pgwire_errors]") {
  hyleon::pgwire::FailureReport caught;
  try {
    throw duckdb::SerializationException("the table changed under this statement");
  } catch (...) {
    caught = DescribeCaughtException("fallback");
  }
  hyleon::pgwire::FailureReport current;
  try {
    throw duckdb::SerializationException("the table changed under this statement");
  } catch (...) {
    current = DescribeCurrentException("fallback");
  }
  REQUIRE((caught.message == current.message));
  REQUIRE((caught.sqlstate == current.sqlstate));
}

TEST_CASE("a duckdb exception keeps its class when it reaches the std::exception entry",
          "[pgwire_errors]") {
  struct TypedCase {
    duckdb::ExceptionType type;
    const char* message;
    std::string_view expected;
  };
  const std::array<TypedCase, 6> kCases = {{
      {duckdb::ExceptionType::CONSTRAINT, "Violates UNIQUE constraint", sqlstate::UNIQUE_VIOLATION},
      {duckdb::ExceptionType::SERIALIZATION, "the table changed under this statement",
       sqlstate::SERIALIZATION_FAILURE},
      {duckdb::ExceptionType::PERMISSION, "Cannot update a view", sqlstate::INSUFFICIENT_PRIVILEGE},
      {duckdb::ExceptionType::NOT_IMPLEMENTED, "this capability is not implemented",
       sqlstate::FEATURE_NOT_SUPPORTED},
      {duckdb::ExceptionType::INTERRUPT, "the query was interrupted from another thread",
       sqlstate::QUERY_CANCELED},
      {duckdb::ExceptionType::OUT_OF_MEMORY, "the query ran out of memory",
       sqlstate::OUT_OF_MEMORY},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.message);
    const hyleon::pgwire::FailureReport report =
        DescribeFailure(duckdb::Exception(test_case.type, test_case.message));
    REQUIRE((report.sqlstate == test_case.expected));
    REQUIRE((report.sqlstate ==
             DescribeFailure(duckdb::ErrorData(test_case.type, test_case.message)).sqlstate));
  }
}

TEST_CASE("a plain std::exception keeps its own message and reports an internal error",
          "[pgwire_errors]") {
  const std::runtime_error error("unrelated");
  const hyleon::pgwire::FailureReport report = DescribeFailure(error);
  REQUIRE((report.message == "unrelated"));
  REQUIRE((report.sqlstate == sqlstate::INTERNAL_ERROR));
}

TEST_CASE("a failure report copies its message and sqlstate", "[pgwire_errors]") {
  const hyleon::pgwire::FailureReport original{"message", "42P01"};
  REQUIRE((hyleon::pgwire::FailureReport(original).message == original.message));
  REQUIRE((hyleon::pgwire::FailureReport(original).sqlstate == original.sqlstate));
}

TEST_CASE("a metadata backend failure keeps the class its text names", "[pgwire_errors]") {
  struct MetadataCase {
    const char* name;
    const char* message;
    std::string_view expected;
  };
  const std::array<MetadataCase, 13> kCases = {{
      {"unique violation, libpq text",
       "metadata: cannot create table: duplicate key value violates unique constraint "
       "\"hyleon_table_schema_id_name_key\"",
       sqlstate::UNIQUE_VIOLATION},
      {"unique violation, older libpq text",
       "metadata: statement failed: duplicate key value violates unique constraint "
       "\"hyleon_catalog_name_key\"",
       sqlstate::UNIQUE_VIOLATION},
      {"foreign key violation",
       "metadata: cannot drop table: insert or update on table "
       "\"hyleon_table\" violates foreign key constraint \"hyleon_table_schema_id_fkey\"",
       sqlstate::FOREIGN_KEY_VIOLATION},
      {"check violation",
       "metadata: cannot write statistics: new row for relation "
       "\"hyleon_metadata_version\" violates check constraint \"hyleon_metadata_version_id_check\"",
       sqlstate::CHECK_VIOLATION},
      {"object already exists",
       "metadata: cannot create schema: relation \"hyleon_schema\" "
       "already exists",
       sqlstate::DUPLICATE_OBJECT},
      {"schema already exists",
       "metadata: cannot create schema: schema with name \"analytics\" "
       "already exists",
       sqlstate::DUPLICATE_SCHEMA},
      {"object does not exist",
       "metadata: statement failed: relation \"hyleon_table\" "
       "does not exist",
       sqlstate::UNDEFINED_OBJECT},
      {"file missing",
       "metadata: statement failed: could not open file \"base/hyleon.duckdb\": "
       "No such file or directory",
       sqlstate::UNDEFINED_FILE},
      {"connection refused",
       "metadata: cannot connect to PostgreSQL: could not connect to "
       "server: Connection refused",
       sqlstate::SYSTEM_ERROR},
      {"non numeric text",
       "metadata: column \"id\" holds a value that is not an integer: "
       "\"not-a-number\"",
       sqlstate::INVALID_TEXT_REPRESENTATION},
      {"schema too new",
       "metadata: the registry records a schema version that is newer than "
       "this build: schema version 7 is newer than version 5",
       sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE},
      {"commit failed",
       "metadata: cannot commit the metadata transaction: current transaction "
       "is aborted",
       sqlstate::SERIALIZATION_FAILURE},
      {"unclassified text",
       "metadata: the catalog carries a declaration this build does not "
       "know",
       sqlstate::INTERNAL_ERROR},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.name);
    REQUIRE((SqlStateForMessage(test_case.message) == test_case.expected));
  }
}

namespace {

constexpr std::array<duckdb::ExceptionType, 45> kExceptionTypes = {{
    duckdb::ExceptionType::INVALID,
    duckdb::ExceptionType::OUT_OF_RANGE,
    duckdb::ExceptionType::CONVERSION,
    duckdb::ExceptionType::UNKNOWN_TYPE,
    duckdb::ExceptionType::DECIMAL,
    duckdb::ExceptionType::MISMATCH_TYPE,
    duckdb::ExceptionType::DIVIDE_BY_ZERO,
    duckdb::ExceptionType::OBJECT_SIZE,
    duckdb::ExceptionType::INVALID_TYPE,
    duckdb::ExceptionType::SERIALIZATION,
    duckdb::ExceptionType::TRANSACTION,
    duckdb::ExceptionType::NOT_IMPLEMENTED,
    duckdb::ExceptionType::EXPRESSION,
    duckdb::ExceptionType::CATALOG,
    duckdb::ExceptionType::PARSER,
    duckdb::ExceptionType::PLANNER,
    duckdb::ExceptionType::SCHEDULER,
    duckdb::ExceptionType::EXECUTOR,
    duckdb::ExceptionType::CONSTRAINT,
    duckdb::ExceptionType::INDEX,
    duckdb::ExceptionType::STAT,
    duckdb::ExceptionType::CONNECTION,
    duckdb::ExceptionType::SYNTAX,
    duckdb::ExceptionType::SETTINGS,
    duckdb::ExceptionType::BINDER,
    duckdb::ExceptionType::NETWORK,
    duckdb::ExceptionType::OPTIMIZER,
    duckdb::ExceptionType::NULL_POINTER,
    duckdb::ExceptionType::IO,
    duckdb::ExceptionType::INTERRUPT,
    duckdb::ExceptionType::FATAL,
    duckdb::ExceptionType::INTERNAL,
    duckdb::ExceptionType::INVALID_INPUT,
    duckdb::ExceptionType::OUT_OF_MEMORY,
    duckdb::ExceptionType::PERMISSION,
    duckdb::ExceptionType::PARAMETER_NOT_RESOLVED,
    duckdb::ExceptionType::PARAMETER_NOT_ALLOWED,
    duckdb::ExceptionType::DEPENDENCY,
    duckdb::ExceptionType::HTTP,
    duckdb::ExceptionType::MISSING_EXTENSION,
    duckdb::ExceptionType::AUTOLOAD,
    duckdb::ExceptionType::SEQUENCE,
    duckdb::ExceptionType::INVALID_CONFIGURATION,
    duckdb::ExceptionType::DATA_CORRUPTION,
    duckdb::ExceptionType::RESOURCE_IN_USE,
}};

}

struct PinnedCase {
  duckdb::ExceptionType type;
  std::string_view expected;
};

constexpr std::array<PinnedCase, 45> kPinnedSqlStates = {{
    {duckdb::ExceptionType::INVALID, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::OUT_OF_RANGE, sqlstate::INVALID_TEXT_REPRESENTATION},
    {duckdb::ExceptionType::CONVERSION, sqlstate::INVALID_TEXT_REPRESENTATION},
    {duckdb::ExceptionType::UNKNOWN_TYPE, sqlstate::DATATYPE_MISMATCH},
    {duckdb::ExceptionType::DECIMAL, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::MISMATCH_TYPE, sqlstate::DATATYPE_MISMATCH},
    {duckdb::ExceptionType::DIVIDE_BY_ZERO, sqlstate::INVALID_TEXT_REPRESENTATION},
    {duckdb::ExceptionType::OBJECT_SIZE, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::INVALID_TYPE, sqlstate::INVALID_TEXT_REPRESENTATION},
    {duckdb::ExceptionType::SERIALIZATION, sqlstate::SERIALIZATION_FAILURE},
    {duckdb::ExceptionType::TRANSACTION, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::NOT_IMPLEMENTED, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::EXPRESSION, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::CATALOG, sqlstate::UNDEFINED_TABLE},
    {duckdb::ExceptionType::PARSER, sqlstate::SYNTAX_ERROR},
    {duckdb::ExceptionType::PLANNER, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::SCHEDULER, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::EXECUTOR, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::CONSTRAINT, sqlstate::INTEGRITY_CONSTRAINT_VIOLATION},
    {duckdb::ExceptionType::INDEX, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::STAT, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::CONNECTION, sqlstate::CONNECTION_FAILURE},
    {duckdb::ExceptionType::SYNTAX, sqlstate::SYNTAX_ERROR},
    {duckdb::ExceptionType::SETTINGS, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::BINDER, sqlstate::DATATYPE_MISMATCH},
    {duckdb::ExceptionType::NETWORK, sqlstate::IO_ERROR},
    {duckdb::ExceptionType::OPTIMIZER, sqlstate::SYSTEM_ERROR},
    {duckdb::ExceptionType::NULL_POINTER, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::IO, sqlstate::IO_ERROR},
    {duckdb::ExceptionType::INTERRUPT, sqlstate::QUERY_CANCELED},
    {duckdb::ExceptionType::FATAL, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::INTERNAL, sqlstate::INTERNAL_ERROR},
    {duckdb::ExceptionType::INVALID_INPUT, sqlstate::INVALID_TEXT_REPRESENTATION},
    {duckdb::ExceptionType::OUT_OF_MEMORY, sqlstate::OUT_OF_MEMORY},
    {duckdb::ExceptionType::PERMISSION, sqlstate::INSUFFICIENT_PRIVILEGE},
    {duckdb::ExceptionType::PARAMETER_NOT_RESOLVED, sqlstate::INDETERMINATE_DATATYPE},
    {duckdb::ExceptionType::PARAMETER_NOT_ALLOWED, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::DEPENDENCY, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::HTTP, sqlstate::IO_ERROR},
    {duckdb::ExceptionType::MISSING_EXTENSION, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::AUTOLOAD, sqlstate::FEATURE_NOT_SUPPORTED},
    {duckdb::ExceptionType::SEQUENCE, sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE},
    {duckdb::ExceptionType::INVALID_CONFIGURATION, sqlstate::INVALID_PARAMETER_VALUE},
    {duckdb::ExceptionType::DATA_CORRUPTION, sqlstate::DATA_CORRUPTED},
    {duckdb::ExceptionType::RESOURCE_IN_USE, sqlstate::OBJECT_IN_USE},
}};

TEST_CASE("every exception type pins one sqlstate value", "[pgwire_errors]") {
  REQUIRE((kPinnedSqlStates.size() == kExceptionTypes.size()));
  for (const auto& test_case : kPinnedSqlStates) {
    const std::string message =
        duckdb::Exception::ExceptionTypeToString(test_case.type) + " Error: detail";
    INFO(message);
    REQUIRE((SqlStateFor(test_case.type, "detail") == test_case.expected));
    REQUIRE((SqlStateForMessage(message) == test_case.expected));
  }
  std::size_t covered = 0;
  for (const auto type : kExceptionTypes) {
    const auto* const found = std::ranges::find_if(
        kPinnedSqlStates, [type](const PinnedCase& entry) { return entry.type == type; });
    if (found != kPinnedSqlStates.end()) {
      ++covered;
    }
  }
  REQUIRE((covered == kExceptionTypes.size()));
}

TEST_CASE("a data exception picks its class 22 subclass from what failed", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Type BIGINT with value 9223372036854775808 can't be cast because the value "
                       "is out of range for the destination type INT64") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE, "interval value is out of range") ==
           sqlstate::DATETIME_FIELD_OVERFLOW));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE, "Date out of range: 100009999-12-31") ==
           sqlstate::DATETIME_FIELD_OVERFLOW));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775808' to INT64") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INVALID_INPUT,
                       "Casting value \"99999999999999999999.0\" to type DECIMAL(4,0) failed: "
                       "value is out of range!") == sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string 'not-a-number' to INT64") ==
           sqlstate::INVALID_TEXT_REPRESENTATION));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "The value is too long to fit into type BLOB(3)") ==
           sqlstate::STRING_DATA_RIGHT_TRUNCATION));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Overflow in multiplication of INT32 (2921939 * 1000000000)!") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Overflow in repeated aggregate state combine") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
}

TEST_CASE("a value that only overflows the signed bound is out of range", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775807' to INT64") ==
           sqlstate::INVALID_TEXT_REPRESENTATION));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775808' to INT64") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '-9223372036854775808' to INT64") ==
           sqlstate::INVALID_TEXT_REPRESENTATION));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '-9223372036854775809' to INT64") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '2147483648' to INT32") ==
           sqlstate::NUMERIC_VALUE_OUT_OF_RANGE));
}

TEST_CASE("a user level type problem is told apart from a system error", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::UNKNOWN_TYPE, "Could not resolve type foo") ==
           sqlstate::DATATYPE_MISMATCH));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::UNKNOWN_TYPE, "Could not resolve type foo") !=
           sqlstate::SYSTEM_ERROR));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::STAT,
                       "Statistics for column \"payload\" are not available") ==
           sqlstate::UNDEFINED_COLUMN));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::STAT,
                       "Statistics for column \"payload\" are not available") !=
           sqlstate::SYSTEM_ERROR));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::EXPRESSION,
                       "Expression Error: unknown scalar function") == sqlstate::SYSTEM_ERROR));
  REQUIRE(
      (SqlStateFor(duckdb::ExceptionType::PLANNER, "unable to plan") == sqlstate::SYSTEM_ERROR));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::EXECUTOR, "unable to execute") ==
           sqlstate::SYSTEM_ERROR));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OPTIMIZER, "unable to optimize") ==
           sqlstate::SYSTEM_ERROR));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INDEX, "unable to build the index") ==
           sqlstate::SYSTEM_ERROR));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::SCHEDULER, "unable to schedule the task") ==
           sqlstate::SYSTEM_ERROR));
}

TEST_CASE("an exception type the table never learned about is a safe internal error",
          "[pgwire_errors]") {
  const int beyond_the_enum = std::stoi("200");
  const auto unknown = static_cast<duckdb::ExceptionType>(beyond_the_enum);
  REQUIRE((SqlStateFor(unknown, "some future duckdb failure") == sqlstate::INTERNAL_ERROR));
  const int also_beyond_the_enum = std::stoi("255");
  const auto also_unknown = static_cast<duckdb::ExceptionType>(also_beyond_the_enum);
  REQUIRE((SqlStateFor(also_unknown, "another") == sqlstate::INTERNAL_ERROR));
}

TEST_CASE("a division by zero keeps one class on every path that reports it", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::DIVIDE_BY_ZERO, "division by zero") ==
           sqlstate::DIVISION_BY_ZERO));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION, "division by zero") ==
           sqlstate::DIVISION_BY_ZERO));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INVALID_INPUT, "Division by zero!") ==
           sqlstate::DIVISION_BY_ZERO));
}

TEST_CASE("constraint, transaction, column and file failures keep their PostgreSQL class",
          "[pgwire_errors]") {
  struct SqlStateCase {
    const char* name;
    duckdb::ExceptionType type;
    const char* message;
    std::string_view expected;
  };
  const std::array<SqlStateCase, 11> kCases = {{
      {"foreign key", duckdb::ExceptionType::CONSTRAINT,
       R"(Violates foreign key constraint "fk_child")", sqlstate::FOREIGN_KEY_VIOLATION},
      {"check constraint", duckdb::ExceptionType::CONSTRAINT,
       R"(CHECK constraint failed on table "child")", sqlstate::CHECK_VIOLATION},
      {"nested begin", duckdb::ExceptionType::TRANSACTION,
       "cannot start a transaction within a transaction", sqlstate::ACTIVE_SQL_TRANSACTION},
      {"commit without a transaction", duckdb::ExceptionType::TRANSACTION,
       "cannot commit - no transaction is active", sqlstate::NO_ACTIVE_SQL_TRANSACTION},
      {"ambiguous column", duckdb::ExceptionType::BINDER,
       R"(Ambiguous reference to column name "id" (use: "t.id" or "u.id"))",
       sqlstate::AMBIGUOUS_COLUMN},
      {"missing file", duckdb::ExceptionType::IO,
       R"(Cannot open file "missing.csv": No such file or directory)", sqlstate::UNDEFINED_FILE},
      {"connection", duckdb::ExceptionType::CONNECTION, "the connection is gone",
       sqlstate::CONNECTION_FAILURE},
      {"sequence at its maximum", duckdb::ExceptionType::SEQUENCE,
       R"(nextval: reached maximum value of sequence "s" (3))", sqlstate::SEQUENCE_LIMIT_EXCEEDED},
      {"sequence not yet used", duckdb::ExceptionType::SEQUENCE,
       "currval: sequence is not yet defined in this session",
       sqlstate::OBJECT_NOT_IN_PREREQUISITE_STATE},
      {"object in use", duckdb::ExceptionType::RESOURCE_IN_USE,
       R"(Cannot open database "db" because it is already open)", sqlstate::OBJECT_IN_USE},
      {"data corruption", duckdb::ExceptionType::DATA_CORRUPTION, "invalid validity mask",
       sqlstate::DATA_CORRUPTED},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.name);
    REQUIRE((SqlStateFor(test_case.type, test_case.message) == test_case.expected));
    const std::string prefixed =
        duckdb::Exception::ExceptionTypeToString(test_case.type) + " Error: " + test_case.message;
    REQUIRE((SqlStateForMessage(prefixed) == test_case.expected));
  }
}

TEST_CASE("a fatal exception keeps its own class on every describe entry", "[pgwire_errors]") {
  const auto requires_rethrow = [](const std::exception_ptr& thrown, const char* name) {
    INFO(name);
    bool rethrown = false;
    try {
      std::rethrow_exception(thrown);
    } catch (const std::exception& caught) {
      try {
        hyleon::pgwire::RethrowIfFatal(caught);
      } catch (...) {
        rethrown = true;
      }
    }
    REQUIRE(rethrown);
  };
  const auto thrown_out_of_memory = [] {
    try {
      throw std::bad_alloc();
    } catch (...) {
      return std::current_exception();
    }
  };
  {
    try {
      throw duckdb::OutOfMemoryException("the query ran out of memory");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(hyleon::pgwire::IsFatalException(thrown));
      requires_rethrow(thrown, "out of memory");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const hyleon::pgwire::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == sqlstate::OUT_OF_MEMORY));
        REQUIRE((described.message.find("the query ran out of memory") != std::string::npos));
        hyleon::pgwire::FailureReport caught_report;
        try {
          std::rethrow_exception(thrown);
        } catch (...) {
          caught_report = DescribeCaughtException("fallback");
        }
        REQUIRE((caught_report.sqlstate == sqlstate::OUT_OF_MEMORY));
        REQUIRE((caught_report.message == described.message));
      }
    }
  }
  {
    try {
      throw duckdb::InterruptException();
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(hyleon::pgwire::IsFatalException(thrown));
      requires_rethrow(thrown, "interrupt");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        REQUIRE((DescribeFailure(caught).sqlstate == sqlstate::QUERY_CANCELED));
      }
    }
  }
  {
    try {
      throw duckdb::IOException("IO Error: Could not write to file: disk quota exceeded");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(
          hyleon::pgwire::IsFatalException(thrown, hyleon::pgwire::FailureGranularity::Protocol));
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        REQUIRE((DescribeFailure(caught).sqlstate != sqlstate::INTERNAL_ERROR));
      }
    }
  }
  {
    try {
      throw duckdb::FatalException("a fatal engine failure");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(hyleon::pgwire::IsFatalException(thrown));
      requires_rethrow(thrown, "fatal");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const hyleon::pgwire::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == sqlstate::INTERNAL_ERROR));
        REQUIRE((described.message.find("a fatal engine failure") != std::string::npos));
      }
    }
  }
  {
    try {
      throw duckdb::InternalException("an internal engine failure");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(hyleon::pgwire::IsFatalException(thrown));
      requires_rethrow(thrown, "internal");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const hyleon::pgwire::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == sqlstate::INTERNAL_ERROR));
        REQUIRE((described.message.find("an internal engine failure") != std::string::npos));
      }
    }
  }
  {
    const auto thrown = thrown_out_of_memory();
    REQUIRE(hyleon::pgwire::IsFatalException(thrown));
    requires_rethrow(thrown, "bad_alloc");
    try {
      std::rethrow_exception(thrown);
    } catch (const std::exception& caught) {
      const hyleon::pgwire::FailureReport described = DescribeFailure(caught);
      REQUIRE((described.sqlstate == sqlstate::OUT_OF_MEMORY));
      REQUIRE(!described.message.empty());
      hyleon::pgwire::FailureReport caught_report;
      try {
        std::rethrow_exception(thrown);
      } catch (...) {
        caught_report = DescribeCaughtException("fallback");
      }
      REQUIRE((caught_report.sqlstate == sqlstate::OUT_OF_MEMORY));
    }
  }
  REQUIRE_FALSE(hyleon::pgwire::IsFatalException(nullptr));
}

TEST_CASE("a failure that is not fatal is still translated and not rethrown", "[pgwire_errors]") {
  struct OrdinaryThrown {};
  const std::array<std::exception_ptr, 3> kOrdinary = {{
      []() -> std::exception_ptr {
        try {
          throw duckdb::ConstraintException("Violates UNIQUE constraint: events.id");
        } catch (...) {
          return std::current_exception();
        }
      }(),
      []() -> std::exception_ptr {
        try {
          throw duckdb::SyntaxException("syntax error at or near \"selct\"");
        } catch (...) {
          return std::current_exception();
        }
      }(),
      []() -> std::exception_ptr {
        try {
          throw std::runtime_error("the connection went away");
        } catch (...) {
          return std::current_exception();
        }
      }(),
  }};
  const std::array<std::string_view, 3> kExpected = {{
      sqlstate::UNIQUE_VIOLATION,
      sqlstate::SYNTAX_ERROR,
      SqlStateForMessage("the connection went away"),
  }};
  for (std::size_t index = 0; index < kOrdinary.size(); index++) {
    INFO(kExpected.at(index));
    REQUIRE_FALSE(hyleon::pgwire::IsFatalException(kOrdinary.at(index)));
    bool rethrown = false;
    hyleon::pgwire::FailureReport described;
    try {
      std::rethrow_exception(kOrdinary.at(index));
    } catch (const std::exception& caught) {
      try {
        hyleon::pgwire::RethrowIfFatal(caught);
      } catch (...) {
        rethrown = true;
      }
      REQUIRE_FALSE(rethrown);
      described = DescribeFailure(caught);
    }
    REQUIRE((described.sqlstate == kExpected.at(index)));
  }

  bool rethrown = true;
  hyleon::pgwire::FailureReport undescribed;
  try {
    throw OrdinaryThrown{};
  } catch (...) {
    REQUIRE_FALSE(hyleon::pgwire::IsFatalException(std::current_exception()));
    try {
      throw;
    } catch (...) {
      rethrown = false;
    }
    undescribed = DescribeCaughtException("the operation could not be described");
  }
  REQUIRE_FALSE(rethrown);
  REQUIRE((undescribed.message == "the operation could not be described"));
  REQUIRE((undescribed.sqlstate == sqlstate::INTERNAL_ERROR));
}

namespace {

using hyleon::pgwire::FailureGranularity;

template <class FN>
bool RethrownAt(FN&& raise, FailureGranularity scope) {
  try {
    std::forward<FN>(raise)();
  } catch (const std::exception& error) {
    try {
      hyleon::pgwire::RethrowIfFatal(error, scope);
    } catch (...) {
      return true;
    }
  }
  return false;
}

const auto kRaiseLockConflict = [] {
  throw duckdb::IOException("Cannot open file \"metadata.duckdb.wal\": the file is locked");
};
const auto kRaiseMissingDirectory = [] {
  throw duckdb::IOException(
      "Cannot open file \"/tmp/hyleon-scratch/absent/data.lance\": No such file or directory");
};
const auto kRaiseCorruptDisk = [] { throw duckdb::IOException("IO Error: a corrupt data file"); };
const auto kRaiseOutOfMemory = [] {
  throw duckdb::OutOfMemoryException("the query ran out of memory");
};
const auto kRaiseInterrupt = [] { throw duckdb::InterruptException(); };
const auto kRaiseFatal = [] { throw duckdb::FatalException("a fatal engine failure"); };
const auto kRaiseInternal = [] { throw duckdb::InternalException("an internal engine failure"); };
const auto kRaiseBadAlloc = [] { throw std::bad_alloc(); };

}

TEST_CASE("an ordinary io failure is recovered at row scope and fatal above it",
          "[pgwire_errors]") {
  REQUIRE_FALSE(RethrownAt(kRaiseLockConflict, FailureGranularity::Row));
  REQUIRE(RethrownAt(kRaiseLockConflict, FailureGranularity::Protocol));
  REQUIRE(RethrownAt(kRaiseLockConflict, FailureGranularity::Process));

  REQUIRE_FALSE(RethrownAt(kRaiseMissingDirectory, FailureGranularity::Row));
  REQUIRE(RethrownAt(kRaiseMissingDirectory, FailureGranularity::Protocol));

  REQUIRE(RethrownAt(kRaiseCorruptDisk, FailureGranularity::Protocol));
  REQUIRE(RethrownAt(kRaiseCorruptDisk, FailureGranularity::Process));

  const duckdb::IOException lock_conflict("the file is locked");
  REQUIRE((hyleon::pgwire::GranularityFor(lock_conflict) == FailureGranularity::Protocol));
}

TEST_CASE("a lock conflict io failure is translated instead of rethrown", "[pgwire_errors]") {
  const duckdb::IOException lock_conflict(
      "Cannot open file \"x\": the file is locked by another process");
  REQUIRE_NOTHROW(hyleon::pgwire::RethrowIfFatal(lock_conflict));
  REQUIRE((DescribeFailure(lock_conflict).sqlstate == sqlstate::IO_ERROR));
}

TEST_CASE("a missing directory io failure keeps its own Postgres class", "[pgwire_errors]") {
  const duckdb::IOException missing(
      "Cannot open file \"/tmp/absent/x.lance\": No such file or directory");
  REQUIRE_NOTHROW(hyleon::pgwire::RethrowIfFatal(missing));
  REQUIRE((DescribeFailure(missing).sqlstate == sqlstate::UNDEFINED_FILE));
}

TEST_CASE("every remaining fatal class stays fatal at every scope", "[pgwire_errors]") {
  REQUIRE(RethrownAt(kRaiseOutOfMemory, FailureGranularity::Row));
  REQUIRE(RethrownAt(kRaiseInterrupt, FailureGranularity::Row));
  REQUIRE(RethrownAt(kRaiseFatal, FailureGranularity::Row));
  REQUIRE(RethrownAt(kRaiseInternal, FailureGranularity::Row));
  REQUIRE(RethrownAt(kRaiseBadAlloc, FailureGranularity::Row));

  const duckdb::OutOfMemoryException out_of_memory("out of memory");
  const duckdb::InterruptException interrupt;
  const duckdb::FatalException fatal("a fatal engine failure");
  const duckdb::InternalException internal("an internal engine failure");
  const std::bad_alloc bad_alloc{};

  for (const auto scope :
       {FailureGranularity::Row, FailureGranularity::Protocol, FailureGranularity::Process}) {
    REQUIRE(hyleon::pgwire::IsFatalException(out_of_memory, scope));
    REQUIRE(hyleon::pgwire::IsFatalException(bad_alloc, scope));
    REQUIRE(hyleon::pgwire::IsFatalException(interrupt, scope));
    REQUIRE(hyleon::pgwire::IsFatalException(internal, scope));
    REQUIRE(hyleon::pgwire::IsFatalException(fatal, scope));
  }

  REQUIRE((hyleon::pgwire::GranularityFor(interrupt) == FailureGranularity::Row));
  REQUIRE((hyleon::pgwire::GranularityFor(fatal) == FailureGranularity::Row));
  REQUIRE((hyleon::pgwire::GranularityFor(internal) == FailureGranularity::Process));
}
