#include "hyleon/common/failure/errors.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "catch.hpp"
#include "duckdb/common/exception.hpp"
using namespace ::hyleon::common;

using ::hyleon::common::DescribeCaughtException;
using ::hyleon::common::DescribeCurrentException;
using ::hyleon::common::DescribeFailure;
using ::hyleon::common::SqlStateFor;
using ::hyleon::common::SqlStateForMessage;

TEST_CASE("a read only catalog refuses a write with its own class", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PERMISSION,
                       "Cannot execute INSERT: the Lance catalog is attached read only") ==
           hyleon::common::kReadOnlySqlTransaction));
  REQUIRE(
      (SqlStateFor(duckdb::ExceptionType::NOT_IMPLEMENTED,
                   "Cannot change the tables of catalog \"roam\": it is registered read only") ==
       hyleon::common::kReadOnlySqlTransaction));
  REQUIRE((SqlStateForMessage("Permission Error: Cannot execute ALTER TABLE: the Lance catalog is "
                              "attached read only") == hyleon::common::kReadOnlySqlTransaction));
}

TEST_CASE("a permission refusal stays a privilege problem", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PERMISSION, "Cannot update a view") ==
           hyleon::common::kInsufficientPrivilege));
  REQUIRE((SqlStateForMessage("Permission Error: Cannot update a view") ==
           hyleon::common::kInsufficientPrivilege));
}

TEST_CASE("a capability the catalog does not have is unsupported", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::NOT_IMPLEMENTED,
                       "Cannot rename a table of this catalog: it is a directory namespace") ==
           hyleon::common::kFeatureNotSupported));
}

TEST_CASE("a lost compare and swap is retryable", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::SERIALIZATION,
                       "Table t was changed concurrently: the version this statement read is not "
                       "the one the registry now holds") == hyleon::common::kSerializationFailure));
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
                          "ANALYZE TABLE again") == hyleon::common::kSerializationFailure));
  REQUIRE((SqlStateForMessage("Serialization Error: Table t was changed concurrently: the version "
                              "this statement read is not the one the registry now holds; run "
                              "ALTER TABLE ... RENAME TO again") ==
           hyleon::common::kSerializationFailure));
  REQUIRE(
      (SqlStateForMessage("Mismatch Type Error: Type VARCHAR does not match with Type INTEGER") ==
       hyleon::common::kDatatypeMismatch));
  REQUIRE((SqlStateForMessage("Decimal Error: The scale of the decimal is out of range") ==
           hyleon::common::kInvalidParameterValue));
  REQUIRE((SqlStateForMessage("Object Size Error: The object is too large") ==
           hyleon::common::kInvalidParameterValue));
  REQUIRE((SqlStateForMessage("Invalid type Error: Cannot cast to an invalid type") ==
           hyleon::common::kInvalidTextRepresentation));
  REQUIRE((SqlStateForMessage("Missing Extension Error: extension \"lance\" is not loaded") ==
           hyleon::common::kFeatureNotSupported));
  REQUIRE((SqlStateForMessage("Extension Autoloading Error: could not autoload extension") ==
           hyleon::common::kFeatureNotSupported));
  REQUIRE((SqlStateForMessage("Dependency Error: cannot drop the object another one depends on") ==
           hyleon::common::kFeatureNotSupported));
}

TEST_CASE("transaction and constraint messages agree with their typed counterparts",
          "[pgwire_errors]") {
  REQUIRE(
      (SqlStateForMessage("Transaction Error: cannot start a transaction within a transaction") ==
       hyleon::common::kActiveSqlTransaction));
  REQUIRE(
      (SqlStateForMessage("Transaction Error: cannot start a transaction within a transaction") ==
       SqlStateFor(duckdb::ExceptionType::TRANSACTION,
                   "cannot start a transaction within a transaction")));
  REQUIRE((SqlStateForMessage(
               "TransactionContext Error: current transaction is aborted, commands ignored until "
               "end of transaction block") == hyleon::common::kInFailedSqlTransaction));
  REQUIRE((SqlStateForMessage("Constraint Error: Violates UNIQUE constraint") ==
           hyleon::common::kUniqueViolation));
  REQUIRE((SqlStateForMessage("Constraint Error: Violates UNIQUE constraint") ==
           SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "Violates UNIQUE constraint")));
}

TEST_CASE("a constraint that is not unique is told apart from the generic one", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "NOT NULL constraint failed: t.label") ==
           hyleon::common::kNotNullViolation));
  REQUIRE((SqlStateForMessage("Constraint Error: NOT NULL constraint failed: t.label") ==
           hyleon::common::kNotNullViolation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "NULL result in a non-nullable column") ==
           hyleon::common::kNotNullViolation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "the row conflicts with a check") ==
           hyleon::common::kIntegrityConstraintViolation));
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
       duckdb::ExceptionType::CATALOG, true, hyleon::common::kDuplicateSchema},
      {"missing schema", "Catalog Error: Schema with name \"s\" does not exist!", std::nullopt,
       true, hyleon::common::kInvalidSchemaName},
      {"duplicate database", "Catalog Error: Database with name \"d\" already exists!",
       duckdb::ExceptionType::CATALOG, true, hyleon::common::kDuplicateDatabase},
      {"duplicate catalog alias", "Catalog Error: Catalog with name \"c\" already exists!",
       std::nullopt, true, hyleon::common::kDuplicateDatabase},
      {"missing catalog, typed", "Catalog with name c does not exist!",
       duckdb::ExceptionType::CATALOG, false, hyleon::common::kInvalidCatalogName},
      {"missing catalog, binder message", "Binder Error: Catalog c does not exist!", std::nullopt,
       true, hyleon::common::kInvalidCatalogName},
      {"missing column under a catalog error", "Referenced column \"x\" not found in FROM clause!",
       duckdb::ExceptionType::BINDER, false, hyleon::common::kUndefinedColumn},
      {"duplicate table", "Catalog Error: Table with name \"t\" already exists!",
       duckdb::ExceptionType::CATALOG, true, hyleon::common::kDuplicateTable},
      {"missing setting", "Catalog Error: Setting with name \"s\" does not exist",
       duckdb::ExceptionType::CATALOG, true, hyleon::common::kUndefinedObject},
      {"missing pragma function, typed",
       "Pragma Function with name missing does not exist, but a table function with the same name "
       "exists",
       duckdb::ExceptionType::CATALOG, false, hyleon::common::kUndefinedFunction},
      {"missing pragma function, message",
       "Catalog Error: Pragma Function with name missing does not exist, but a table function "
       "with the same name exists",
       std::nullopt, true, hyleon::common::kUndefinedFunction},
      {"missing scalar function",
       "Catalog Error: Scalar Function with name missing does not exist!", std::nullopt, true,
       hyleon::common::kUndefinedFunction},
      {"missing aggregate function",
       "Catalog Error: Aggregate Function with name missing does not exist!", std::nullopt, true,
       hyleon::common::kUndefinedFunction},
      {"missing table function", "Catalog Error: Table Function with name missing does not exist!",
       std::nullopt, true, hyleon::common::kUndefinedFunction},
      {"missing function, binder message",
       "Binder Error: Function with name \"missing\" does not exist!", std::nullopt, true,
       hyleon::common::kUndefinedFunction},
      {"missing function overload, message",
       "Binder Error: No function matches the given name and argument types 'missing(INTEGER)'. "
       "You might need to add explicit type casts.",
       std::nullopt, true, hyleon::common::kUndefinedFunction},
      {"missing function overload, typed",
       "No function matches the given name and argument types 'missing(INTEGER)'.",
       duckdb::ExceptionType::BINDER, false, hyleon::common::kUndefinedFunction},
      {"missing prepared statement", "Binder Error: Prepared statement s does not exist",
       duckdb::ExceptionType::BINDER, true, hyleon::common::kInvalidSqlStatementName},
      {"missing column on join", "Binder Error: Column \"c\" does not exist on left side of join!",
       duckdb::ExceptionType::BINDER, true, hyleon::common::kUndefinedColumn},
      {"missing column in from clause",
       "Binder Error: Referenced column \"x\" not found in FROM clause!", std::nullopt, true,
       hyleon::common::kUndefinedColumn},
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
  const ::hyleon::common::FailureReport empty = DescribeFailure(no_result);
  REQUIRE((empty.message == ::hyleon::common::kNoResultMessage));
  REQUIRE((empty.sqlstate == hyleon::common::kInternalError));

  const ::hyleon::common::FailureReport custom = DescribeFailure(no_result, "no row came back");
  REQUIRE((custom.message == "no row came back"));
  REQUIRE((custom.sqlstate == hyleon::common::kInternalError));

  duckdb::PreparedStatement* const no_statement = nullptr;
  const ::hyleon::common::FailureReport unprepared = DescribeFailure(no_statement);
  REQUIRE((unprepared.message == ::hyleon::common::kNoResultMessage));
  REQUIRE((unprepared.sqlstate == hyleon::common::kInternalError));

  const ::hyleon::common::FailureReport unprepared_custom =
      DescribeFailure(no_statement, "nothing was prepared");
  REQUIRE((unprepared_custom.message == "nothing was prepared"));
  REQUIRE((unprepared_custom.sqlstate == hyleon::common::kInternalError));

  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  const auto failed = connection.Query("SELECT * FROM missing_relation");
  REQUIRE((failed->HasError()));
  const ::hyleon::common::FailureReport report = DescribeFailure(failed.get());
  REQUIRE((report.message == failed->GetErrorObject().Message()));
  REQUIRE((report.sqlstate == hyleon::common::kUndefinedTable));

  const auto prepared = connection.Prepare("SELECT * FROM missing_relation");
  REQUIRE((prepared->HasError()));
  const ::hyleon::common::FailureReport prepare_report = DescribeFailure(prepared.get());
  REQUIRE((prepare_report.message == prepared->GetErrorObject().Message()));
  REQUIRE((prepare_report.sqlstate == hyleon::common::kUndefinedTable));

  const duckdb::ErrorData binder_error(duckdb::ExceptionType::BINDER,
                                       "Referenced column \"x\" not found in FROM clause!");
  const ::hyleon::common::FailureReport from_error = DescribeFailure(binder_error);
  REQUIRE((from_error.message == binder_error.Message()));
  REQUIRE((from_error.sqlstate == hyleon::common::kUndefinedColumn));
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
       hyleon::common::kDatatypeMismatch},
      {duckdb::ExceptionType::IO, "could not read the footer of the data file",
       hyleon::common::kIoError},
      {duckdb::ExceptionType::CONSTRAINT, "the row conflicts with an existing key",
       hyleon::common::kIntegrityConstraintViolation},
      {duckdb::ExceptionType::SERIALIZATION, "the table changed under this statement",
       hyleon::common::kSerializationFailure},
      {duckdb::ExceptionType::INTERRUPT, "the query was interrupted from another thread",
       hyleon::common::kQueryCanceled},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.message);
    REQUIRE((SqlStateForMessage(test_case.message) == hyleon::common::kInternalError));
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
  const ::hyleon::common::FailureReport report = DescribeFailure(&prepared->GetErrorObject());
  REQUIRE((report.message.find("conflict target are not referenced") != std::string::npos));
  REQUIRE((report.sqlstate == hyleon::common::kDatatypeMismatch));
  REQUIRE((SqlStateForMessage(report.message) == hyleon::common::kDatatypeMismatch));

  const std::string rewritten =
      "ON CONFLICT needs the conflict columns on a Lance table: write ON CONFLICT (id) DO "
      "UPDATE ... or ON CONFLICT (id) DO NOTHING, which the server runs as MERGE INTO";
  REQUIRE((SqlStateForMessage(rewritten) == hyleon::common::kInternalError));
}

TEST_CASE("an error that is not a std::exception is reported with the fallback message",
          "[pgwire_errors]") {
  struct UndescribedThrown {};
  ::hyleon::common::FailureReport described;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    described = DescribeCurrentException("the operation could not be described");
  }
  REQUIRE((described.message == "the operation could not be described"));
  REQUIRE((described.sqlstate == hyleon::common::kInternalError));

  ::hyleon::common::FailureReport named;
  try {
    throw 7;
  } catch (...) {
    named = DescribeCurrentException("a thrown integer");
  }
  REQUIRE((named.message == "a thrown integer"));
  REQUIRE((named.sqlstate == hyleon::common::kInternalError));
}

TEST_CASE("a caught error keeps its text when the handler describes it", "[pgwire_errors]") {
  struct UndescribedThrown {};
  ::hyleon::common::FailureReport described;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    described = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((described.message == "the caught operation has no description"));
  REQUIRE((described.sqlstate == hyleon::common::kInternalError));

  ::hyleon::common::FailureReport typed;
  try {
    throw duckdb::ConstraintException("Violates UNIQUE constraint: events.id");
  } catch (...) {
    typed = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((typed.message == "Constraint Error: Violates UNIQUE constraint: events.id"));
  REQUIRE((typed.sqlstate == hyleon::common::kUniqueViolation));

  ::hyleon::common::FailureReport plain;
  try {
    throw std::runtime_error("the connection went away");
  } catch (...) {
    plain = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((plain.message == "the connection went away"));
  REQUIRE((plain.sqlstate == SqlStateForMessage("the connection went away")));
}

TEST_CASE("the two caught-error entries describe the same error the same way", "[pgwire_errors]") {
  ::hyleon::common::FailureReport caught;
  try {
    throw duckdb::SerializationException("the table changed under this statement");
  } catch (...) {
    caught = DescribeCaughtException("fallback");
  }
  ::hyleon::common::FailureReport current;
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
      {duckdb::ExceptionType::CONSTRAINT, "Violates UNIQUE constraint",
       hyleon::common::kUniqueViolation},
      {duckdb::ExceptionType::SERIALIZATION, "the table changed under this statement",
       hyleon::common::kSerializationFailure},
      {duckdb::ExceptionType::PERMISSION, "Cannot update a view",
       hyleon::common::kInsufficientPrivilege},
      {duckdb::ExceptionType::NOT_IMPLEMENTED, "this capability is not implemented",
       hyleon::common::kFeatureNotSupported},
      {duckdb::ExceptionType::INTERRUPT, "the query was interrupted from another thread",
       hyleon::common::kQueryCanceled},
      {duckdb::ExceptionType::OUT_OF_MEMORY, "the query ran out of memory",
       hyleon::common::kOutOfMemory},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.message);
    const ::hyleon::common::FailureReport report =
        DescribeFailure(duckdb::Exception(test_case.type, test_case.message));
    REQUIRE((report.sqlstate == test_case.expected));
    REQUIRE((report.sqlstate ==
             DescribeFailure(duckdb::ErrorData(test_case.type, test_case.message)).sqlstate));
  }
}

TEST_CASE("a plain std::exception keeps its own message and reports an internal error",
          "[pgwire_errors]") {
  const std::runtime_error error("unrelated");
  const ::hyleon::common::FailureReport report = DescribeFailure(error);
  REQUIRE((report.message == "unrelated"));
  REQUIRE((report.sqlstate == hyleon::common::kInternalError));
}

TEST_CASE("a failure report copies its message and sqlstate", "[pgwire_errors]") {
  const ::hyleon::common::FailureReport original{"message", "42P01"};
  REQUIRE((::hyleon::common::FailureReport(original).message == original.message));
  REQUIRE((::hyleon::common::FailureReport(original).sqlstate == original.sqlstate));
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
       hyleon::common::kUniqueViolation},
      {"unique violation, older libpq text",
       "metadata: statement failed: duplicate key value violates unique constraint "
       "\"hyleon_catalog_name_key\"",
       hyleon::common::kUniqueViolation},
      {"foreign key violation",
       "metadata: cannot drop table: insert or update on table "
       "\"hyleon_table\" violates foreign key constraint \"hyleon_table_schema_id_fkey\"",
       hyleon::common::kForeignKeyViolation},
      {"check violation",
       "metadata: cannot write statistics: new row for relation "
       "\"hyleon_metadata_version\" violates check constraint \"hyleon_metadata_version_id_check\"",
       hyleon::common::kCheckViolation},
      {"object already exists",
       "metadata: cannot create schema: relation \"hyleon_schema\" "
       "already exists",
       hyleon::common::kDuplicateObject},
      {"schema already exists",
       "metadata: cannot create schema: schema with name \"analytics\" "
       "already exists",
       hyleon::common::kDuplicateSchema},
      {"object does not exist",
       "metadata: statement failed: relation \"hyleon_table\" "
       "does not exist",
       hyleon::common::kUndefinedObject},
      {"file missing",
       "metadata: statement failed: could not open file \"base/hyleon.duckdb\": "
       "No such file or directory",
       hyleon::common::kUndefinedFile},
      {"connection refused",
       "metadata: cannot connect to PostgreSQL: could not connect to "
       "server: Connection refused",
       hyleon::common::kSystemError},
      {"non numeric text",
       "metadata: column \"id\" holds a value that is not an integer: "
       "\"not-a-number\"",
       hyleon::common::kInvalidTextRepresentation},
      {"schema too new",
       "metadata: the registry records a schema version that is newer than "
       "this build: schema version 7 is newer than version 5",
       hyleon::common::kObjectNotInPrerequisiteState},
      {"commit failed",
       "metadata: cannot commit the metadata transaction: current transaction "
       "is aborted",
       hyleon::common::kSerializationFailure},
      {"unclassified text",
       "metadata: the catalog carries a declaration this build does not "
       "know",
       hyleon::common::kInternalError},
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
    {duckdb::ExceptionType::INVALID, hyleon::common::kInternalError},
    {duckdb::ExceptionType::OUT_OF_RANGE, hyleon::common::kInvalidTextRepresentation},
    {duckdb::ExceptionType::CONVERSION, hyleon::common::kInvalidTextRepresentation},
    {duckdb::ExceptionType::UNKNOWN_TYPE, hyleon::common::kDatatypeMismatch},
    {duckdb::ExceptionType::DECIMAL, hyleon::common::kInvalidParameterValue},
    {duckdb::ExceptionType::MISMATCH_TYPE, hyleon::common::kDatatypeMismatch},
    {duckdb::ExceptionType::DIVIDE_BY_ZERO, hyleon::common::kInvalidTextRepresentation},
    {duckdb::ExceptionType::OBJECT_SIZE, hyleon::common::kInvalidParameterValue},
    {duckdb::ExceptionType::INVALID_TYPE, hyleon::common::kInvalidTextRepresentation},
    {duckdb::ExceptionType::SERIALIZATION, hyleon::common::kSerializationFailure},
    {duckdb::ExceptionType::TRANSACTION, hyleon::common::kInvalidParameterValue},
    {duckdb::ExceptionType::NOT_IMPLEMENTED, hyleon::common::kFeatureNotSupported},
    {duckdb::ExceptionType::EXPRESSION, hyleon::common::kSystemError},
    {duckdb::ExceptionType::CATALOG, hyleon::common::kUndefinedTable},
    {duckdb::ExceptionType::PARSER, hyleon::common::kSyntaxError},
    {duckdb::ExceptionType::PLANNER, hyleon::common::kSystemError},
    {duckdb::ExceptionType::SCHEDULER, hyleon::common::kSystemError},
    {duckdb::ExceptionType::EXECUTOR, hyleon::common::kSystemError},
    {duckdb::ExceptionType::CONSTRAINT, hyleon::common::kIntegrityConstraintViolation},
    {duckdb::ExceptionType::INDEX, hyleon::common::kSystemError},
    {duckdb::ExceptionType::STAT, hyleon::common::kSystemError},
    {duckdb::ExceptionType::CONNECTION, hyleon::common::kConnectionFailure},
    {duckdb::ExceptionType::SYNTAX, hyleon::common::kSyntaxError},
    {duckdb::ExceptionType::SETTINGS, hyleon::common::kInvalidParameterValue},
    {duckdb::ExceptionType::BINDER, hyleon::common::kDatatypeMismatch},
    {duckdb::ExceptionType::NETWORK, hyleon::common::kIoError},
    {duckdb::ExceptionType::OPTIMIZER, hyleon::common::kSystemError},
    {duckdb::ExceptionType::NULL_POINTER, hyleon::common::kInternalError},
    {duckdb::ExceptionType::IO, hyleon::common::kIoError},
    {duckdb::ExceptionType::INTERRUPT, hyleon::common::kQueryCanceled},
    {duckdb::ExceptionType::FATAL, hyleon::common::kInternalError},
    {duckdb::ExceptionType::INTERNAL, hyleon::common::kInternalError},
    {duckdb::ExceptionType::INVALID_INPUT, hyleon::common::kInvalidTextRepresentation},
    {duckdb::ExceptionType::OUT_OF_MEMORY, hyleon::common::kOutOfMemory},
    {duckdb::ExceptionType::PERMISSION, hyleon::common::kInsufficientPrivilege},
    {duckdb::ExceptionType::PARAMETER_NOT_RESOLVED, hyleon::common::kIndeterminateDatatype},
    {duckdb::ExceptionType::PARAMETER_NOT_ALLOWED, hyleon::common::kFeatureNotSupported},
    {duckdb::ExceptionType::DEPENDENCY, hyleon::common::kFeatureNotSupported},
    {duckdb::ExceptionType::HTTP, hyleon::common::kIoError},
    {duckdb::ExceptionType::MISSING_EXTENSION, hyleon::common::kFeatureNotSupported},
    {duckdb::ExceptionType::AUTOLOAD, hyleon::common::kFeatureNotSupported},
    {duckdb::ExceptionType::SEQUENCE, hyleon::common::kObjectNotInPrerequisiteState},
    {duckdb::ExceptionType::INVALID_CONFIGURATION, hyleon::common::kInvalidParameterValue},
    {duckdb::ExceptionType::DATA_CORRUPTION, hyleon::common::kDataCorrupted},
    {duckdb::ExceptionType::RESOURCE_IN_USE, hyleon::common::kObjectInUse},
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
           hyleon::common::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE, "interval value is out of range") ==
           hyleon::common::kDatetimeFieldOverflow));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE, "Date out of range: 100009999-12-31") ==
           hyleon::common::kDatetimeFieldOverflow));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775808' to INT64") ==
           hyleon::common::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INVALID_INPUT,
                       "Casting value \"99999999999999999999.0\" to type DECIMAL(4,0) failed: "
                       "value is out of range!") == hyleon::common::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string 'not-a-number' to INT64") ==
           hyleon::common::kInvalidTextRepresentation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "The value is too long to fit into type BLOB(3)") ==
           hyleon::common::kStringDataRightTruncation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Overflow in multiplication of INT32 (2921939 * 1000000000)!") ==
           hyleon::common::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Overflow in repeated aggregate state combine") ==
           hyleon::common::kNumericValueOutOfRange));
}

TEST_CASE("a value that only overflows the signed bound is out of range", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775807' to INT64") ==
           hyleon::common::kInvalidTextRepresentation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775808' to INT64") ==
           hyleon::common::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '-9223372036854775808' to INT64") ==
           hyleon::common::kInvalidTextRepresentation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '-9223372036854775809' to INT64") ==
           hyleon::common::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '2147483648' to INT32") ==
           hyleon::common::kNumericValueOutOfRange));
}

TEST_CASE("a user level type problem is told apart from a system error", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::UNKNOWN_TYPE, "Could not resolve type foo") ==
           hyleon::common::kDatatypeMismatch));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::UNKNOWN_TYPE, "Could not resolve type foo") !=
           hyleon::common::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::STAT,
                       "Statistics for column \"payload\" are not available") ==
           hyleon::common::kUndefinedColumn));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::STAT,
                       "Statistics for column \"payload\" are not available") !=
           hyleon::common::kSystemError));
  REQUIRE(
      (SqlStateFor(duckdb::ExceptionType::EXPRESSION,
                   "Expression Error: unknown scalar function") == hyleon::common::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PLANNER, "unable to plan") ==
           hyleon::common::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::EXECUTOR, "unable to execute") ==
           hyleon::common::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OPTIMIZER, "unable to optimize") ==
           hyleon::common::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INDEX, "unable to build the index") ==
           hyleon::common::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::SCHEDULER, "unable to schedule the task") ==
           hyleon::common::kSystemError));
}

TEST_CASE("an exception type the table never learned about is a safe internal error",
          "[pgwire_errors]") {
  const int beyond_the_enum = std::stoi("200");
  const auto unknown = static_cast<duckdb::ExceptionType>(beyond_the_enum);
  REQUIRE((SqlStateFor(unknown, "some future duckdb failure") == hyleon::common::kInternalError));
  const int also_beyond_the_enum = std::stoi("255");
  const auto also_unknown = static_cast<duckdb::ExceptionType>(also_beyond_the_enum);
  REQUIRE((SqlStateFor(also_unknown, "another") == hyleon::common::kInternalError));
}

TEST_CASE("a division by zero keeps one class on every path that reports it", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::DIVIDE_BY_ZERO, "division by zero") ==
           hyleon::common::kDivisionByZero));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION, "division by zero") ==
           hyleon::common::kDivisionByZero));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INVALID_INPUT, "Division by zero!") ==
           hyleon::common::kDivisionByZero));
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
       R"(Violates foreign key constraint "fk_child")", hyleon::common::kForeignKeyViolation},
      {"check constraint", duckdb::ExceptionType::CONSTRAINT,
       R"(CHECK constraint failed on table "child")", hyleon::common::kCheckViolation},
      {"nested begin", duckdb::ExceptionType::TRANSACTION,
       "cannot start a transaction within a transaction", hyleon::common::kActiveSqlTransaction},
      {"commit without a transaction", duckdb::ExceptionType::TRANSACTION,
       "cannot commit - no transaction is active", hyleon::common::kNoActiveSqlTransaction},
      {"ambiguous column", duckdb::ExceptionType::BINDER,
       R"(Ambiguous reference to column name "id" (use: "t.id" or "u.id"))",
       hyleon::common::kAmbiguousColumn},
      {"missing file", duckdb::ExceptionType::IO,
       R"(Cannot open file "missing.csv": No such file or directory)",
       hyleon::common::kUndefinedFile},
      {"connection", duckdb::ExceptionType::CONNECTION, "the connection is gone",
       hyleon::common::kConnectionFailure},
      {"sequence at its maximum", duckdb::ExceptionType::SEQUENCE,
       R"(nextval: reached maximum value of sequence "s" (3))",
       hyleon::common::kSequenceLimitExceeded},
      {"sequence not yet used", duckdb::ExceptionType::SEQUENCE,
       "currval: sequence is not yet defined in this session",
       hyleon::common::kObjectNotInPrerequisiteState},
      {"object in use", duckdb::ExceptionType::RESOURCE_IN_USE,
       R"(Cannot open database "db" because it is already open)", hyleon::common::kObjectInUse},
      {"data corruption", duckdb::ExceptionType::DATA_CORRUPTION, "invalid validity mask",
       hyleon::common::kDataCorrupted},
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
        ::hyleon::common::RethrowIfFatal(caught);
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
      REQUIRE(::hyleon::common::IsFatalException(thrown));
      requires_rethrow(thrown, "out of memory");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const ::hyleon::common::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == hyleon::common::kOutOfMemory));
        REQUIRE((described.message.find("the query ran out of memory") != std::string::npos));
        ::hyleon::common::FailureReport caught_report;
        try {
          std::rethrow_exception(thrown);
        } catch (...) {
          caught_report = DescribeCaughtException("fallback");
        }
        REQUIRE((caught_report.sqlstate == hyleon::common::kOutOfMemory));
        REQUIRE((caught_report.message == described.message));
      }
    }
  }
  {
    try {
      throw duckdb::InterruptException();
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::IsFatalException(thrown));
      requires_rethrow(thrown, "interrupt");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        REQUIRE((DescribeFailure(caught).sqlstate == hyleon::common::kQueryCanceled));
      }
    }
  }
  {
    try {
      throw duckdb::IOException("IO Error: Could not write to file: disk quota exceeded");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::IsFatalException(thrown,
                                                 ::hyleon::common::FailureGranularity::Protocol));
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        REQUIRE((DescribeFailure(caught).sqlstate != hyleon::common::kInternalError));
      }
    }
  }
  {
    try {
      throw duckdb::FatalException("a fatal engine failure");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::IsFatalException(thrown));
      requires_rethrow(thrown, "fatal");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const ::hyleon::common::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == hyleon::common::kInternalError));
        REQUIRE((described.message.find("a fatal engine failure") != std::string::npos));
      }
    }
  }
  {
    try {
      throw duckdb::InternalException("an internal engine failure");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::IsFatalException(thrown));
      requires_rethrow(thrown, "internal");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const ::hyleon::common::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == hyleon::common::kInternalError));
        REQUIRE((described.message.find("an internal engine failure") != std::string::npos));
      }
    }
  }
  {
    const auto thrown = thrown_out_of_memory();
    REQUIRE(::hyleon::common::IsFatalException(thrown));
    requires_rethrow(thrown, "bad_alloc");
    try {
      std::rethrow_exception(thrown);
    } catch (const std::exception& caught) {
      const ::hyleon::common::FailureReport described = DescribeFailure(caught);
      REQUIRE((described.sqlstate == hyleon::common::kOutOfMemory));
      REQUIRE(!described.message.empty());
      ::hyleon::common::FailureReport caught_report;
      try {
        std::rethrow_exception(thrown);
      } catch (...) {
        caught_report = DescribeCaughtException("fallback");
      }
      REQUIRE((caught_report.sqlstate == hyleon::common::kOutOfMemory));
    }
  }
  REQUIRE_FALSE(::hyleon::common::IsFatalException(nullptr));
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
      hyleon::common::kUniqueViolation,
      hyleon::common::kSyntaxError,
      SqlStateForMessage("the connection went away"),
  }};
  for (std::size_t index = 0; index < kOrdinary.size(); index++) {
    INFO(kExpected.at(index));
    REQUIRE_FALSE(::hyleon::common::IsFatalException(kOrdinary.at(index)));
    bool rethrown = false;
    ::hyleon::common::FailureReport described;
    try {
      std::rethrow_exception(kOrdinary.at(index));
    } catch (const std::exception& caught) {
      try {
        ::hyleon::common::RethrowIfFatal(caught);
      } catch (...) {
        rethrown = true;
      }
      REQUIRE_FALSE(rethrown);
      described = DescribeFailure(caught);
    }
    REQUIRE((described.sqlstate == kExpected.at(index)));
  }

  bool rethrown = true;
  ::hyleon::common::FailureReport undescribed;
  try {
    throw OrdinaryThrown{};
  } catch (...) {
    REQUIRE_FALSE(::hyleon::common::IsFatalException(std::current_exception()));
    try {
      throw;
    } catch (...) {
      rethrown = false;
    }
    undescribed = DescribeCaughtException("the operation could not be described");
  }
  REQUIRE_FALSE(rethrown);
  REQUIRE((undescribed.message == "the operation could not be described"));
  REQUIRE((undescribed.sqlstate == hyleon::common::kInternalError));
}

namespace {

using ::hyleon::common::FailureGranularity;

template <class FN>
bool RethrownAt(FN&& raise, FailureGranularity scope) {
  try {
    std::forward<FN>(raise)();
  } catch (const std::exception& error) {
    try {
      ::hyleon::common::RethrowIfFatal(error, scope);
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
  REQUIRE((::hyleon::common::GranularityFor(lock_conflict) == FailureGranularity::Protocol));
}

TEST_CASE("a lock conflict io failure is translated instead of rethrown", "[pgwire_errors]") {
  const duckdb::IOException lock_conflict(
      "Cannot open file \"x\": the file is locked by another process");
  REQUIRE_NOTHROW(::hyleon::common::RethrowIfFatal(lock_conflict));
  REQUIRE((DescribeFailure(lock_conflict).sqlstate == hyleon::common::kIoError));
}

TEST_CASE("a missing directory io failure keeps its own Postgres class", "[pgwire_errors]") {
  const duckdb::IOException missing(
      "Cannot open file \"/tmp/absent/x.lance\": No such file or directory");
  REQUIRE_NOTHROW(::hyleon::common::RethrowIfFatal(missing));
  REQUIRE((DescribeFailure(missing).sqlstate == hyleon::common::kUndefinedFile));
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
    REQUIRE(::hyleon::common::IsFatalException(out_of_memory, scope));
    REQUIRE(::hyleon::common::IsFatalException(bad_alloc, scope));
    REQUIRE(::hyleon::common::IsFatalException(interrupt, scope));
    REQUIRE(::hyleon::common::IsFatalException(internal, scope));
    REQUIRE(::hyleon::common::IsFatalException(fatal, scope));
  }

  REQUIRE((::hyleon::common::GranularityFor(interrupt) == FailureGranularity::Row));
  REQUIRE((::hyleon::common::GranularityFor(fatal) == FailureGranularity::Row));
  REQUIRE((::hyleon::common::GranularityFor(internal) == FailureGranularity::Process));
}
