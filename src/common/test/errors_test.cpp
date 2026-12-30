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
using namespace ::hyleon::common::failure;

using ::hyleon::common::failure::DescribeCaughtException;
using ::hyleon::common::failure::DescribeCurrentException;
using ::hyleon::common::failure::DescribeFailure;
using ::hyleon::common::failure::SqlStateFor;
using ::hyleon::common::failure::SqlStateForMessage;
namespace sqlstate = ::hyleon::common::failure::sqlstate;

TEST_CASE("a read only catalog refuses a write with its own class", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PERMISSION,
                       "Cannot execute INSERT: the Lance catalog is attached read only") ==
           sqlstate::kReadOnlySqlTransaction));
  REQUIRE(
      (SqlStateFor(duckdb::ExceptionType::NOT_IMPLEMENTED,
                   "Cannot change the tables of catalog \"roam\": it is registered read only") ==
       sqlstate::kReadOnlySqlTransaction));
  REQUIRE((SqlStateForMessage("Permission Error: Cannot execute ALTER TABLE: the Lance catalog is "
                              "attached read only") == sqlstate::kReadOnlySqlTransaction));
}

TEST_CASE("a permission refusal stays a privilege problem", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::PERMISSION, "Cannot update a view") ==
           sqlstate::kInsufficientPrivilege));
  REQUIRE((SqlStateForMessage("Permission Error: Cannot update a view") ==
           sqlstate::kInsufficientPrivilege));
}

TEST_CASE("a capability the catalog does not have is unsupported", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::NOT_IMPLEMENTED,
                       "Cannot rename a table of this catalog: it is a directory namespace") ==
           sqlstate::kFeatureNotSupported));
}

TEST_CASE("a lost compare and swap is retryable", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::SERIALIZATION,
                       "Table t was changed concurrently: the version this statement read is not "
                       "the one the registry now holds") == sqlstate::kSerializationFailure));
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
                          "ANALYZE TABLE again") == sqlstate::kSerializationFailure));
  REQUIRE(
      (SqlStateForMessage("Serialization Error: Table t was changed concurrently: the version "
                          "this statement read is not the one the registry now holds; run "
                          "ALTER TABLE ... RENAME TO again") == sqlstate::kSerializationFailure));
  REQUIRE(
      (SqlStateForMessage("Mismatch Type Error: Type VARCHAR does not match with Type INTEGER") ==
       sqlstate::kDatatypeMismatch));
  REQUIRE((SqlStateForMessage("Decimal Error: The scale of the decimal is out of range") ==
           sqlstate::kInvalidParameterValue));
  REQUIRE((SqlStateForMessage("Object Size Error: The object is too large") ==
           sqlstate::kInvalidParameterValue));
  REQUIRE((SqlStateForMessage("Invalid type Error: Cannot cast to an invalid type") ==
           sqlstate::kInvalidTextRepresentation));
  REQUIRE((SqlStateForMessage("Missing Extension Error: extension \"lance\" is not loaded") ==
           sqlstate::kFeatureNotSupported));
  REQUIRE((SqlStateForMessage("Extension Autoloading Error: could not autoload extension") ==
           sqlstate::kFeatureNotSupported));
  REQUIRE((SqlStateForMessage("Dependency Error: cannot drop the object another one depends on") ==
           sqlstate::kFeatureNotSupported));
}

TEST_CASE("transaction and constraint messages agree with their typed counterparts",
          "[pgwire_errors]") {
  REQUIRE(
      (SqlStateForMessage("Transaction Error: cannot start a transaction within a transaction") ==
       sqlstate::kActiveSqlTransaction));
  REQUIRE(
      (SqlStateForMessage("Transaction Error: cannot start a transaction within a transaction") ==
       SqlStateFor(duckdb::ExceptionType::TRANSACTION,
                   "cannot start a transaction within a transaction")));
  REQUIRE((SqlStateForMessage(
               "TransactionContext Error: current transaction is aborted, commands ignored until "
               "end of transaction block") == sqlstate::kInFailedSqlTransaction));
  REQUIRE((SqlStateForMessage("Constraint Error: Violates UNIQUE constraint") ==
           sqlstate::kUniqueViolation));
  REQUIRE((SqlStateForMessage("Constraint Error: Violates UNIQUE constraint") ==
           SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "Violates UNIQUE constraint")));
}

TEST_CASE("a constraint that is not unique is told apart from the generic one", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "NOT NULL constraint failed: t.label") ==
           sqlstate::kNotNullViolation));
  REQUIRE((SqlStateForMessage("Constraint Error: NOT NULL constraint failed: t.label") ==
           sqlstate::kNotNullViolation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "NULL result in a non-nullable column") ==
           sqlstate::kNotNullViolation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONSTRAINT, "the row conflicts with a check") ==
           sqlstate::kIntegrityConstraintViolation));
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
       duckdb::ExceptionType::CATALOG, true, sqlstate::kDuplicateSchema},
      {"missing schema", "Catalog Error: Schema with name \"s\" does not exist!", std::nullopt,
       true, sqlstate::kInvalidSchemaName},
      {"duplicate database", "Catalog Error: Database with name \"d\" already exists!",
       duckdb::ExceptionType::CATALOG, true, sqlstate::kDuplicateDatabase},
      {"duplicate catalog alias", "Catalog Error: Catalog with name \"c\" already exists!",
       std::nullopt, true, sqlstate::kDuplicateDatabase},
      {"missing catalog, typed", "Catalog with name c does not exist!",
       duckdb::ExceptionType::CATALOG, false, sqlstate::kInvalidCatalogName},
      {"missing catalog, binder message", "Binder Error: Catalog c does not exist!", std::nullopt,
       true, sqlstate::kInvalidCatalogName},
      {"missing column under a catalog error", "Referenced column \"x\" not found in FROM clause!",
       duckdb::ExceptionType::BINDER, false, sqlstate::kUndefinedColumn},
      {"duplicate table", "Catalog Error: Table with name \"t\" already exists!",
       duckdb::ExceptionType::CATALOG, true, sqlstate::kDuplicateTable},
      {"missing setting", "Catalog Error: Setting with name \"s\" does not exist",
       duckdb::ExceptionType::CATALOG, true, sqlstate::kUndefinedObject},
      {"missing pragma function, typed",
       "Pragma Function with name missing does not exist, but a table function with the same name "
       "exists",
       duckdb::ExceptionType::CATALOG, false, sqlstate::kUndefinedFunction},
      {"missing pragma function, message",
       "Catalog Error: Pragma Function with name missing does not exist, but a table function "
       "with the same name exists",
       std::nullopt, true, sqlstate::kUndefinedFunction},
      {"missing scalar function",
       "Catalog Error: Scalar Function with name missing does not exist!", std::nullopt, true,
       sqlstate::kUndefinedFunction},
      {"missing aggregate function",
       "Catalog Error: Aggregate Function with name missing does not exist!", std::nullopt, true,
       sqlstate::kUndefinedFunction},
      {"missing table function", "Catalog Error: Table Function with name missing does not exist!",
       std::nullopt, true, sqlstate::kUndefinedFunction},
      {"missing function, binder message",
       "Binder Error: Function with name \"missing\" does not exist!", std::nullopt, true,
       sqlstate::kUndefinedFunction},
      {"missing function overload, message",
       "Binder Error: No function matches the given name and argument types 'missing(INTEGER)'. "
       "You might need to add explicit type casts.",
       std::nullopt, true, sqlstate::kUndefinedFunction},
      {"missing function overload, typed",
       "No function matches the given name and argument types 'missing(INTEGER)'.",
       duckdb::ExceptionType::BINDER, false, sqlstate::kUndefinedFunction},
      {"missing prepared statement", "Binder Error: Prepared statement s does not exist",
       duckdb::ExceptionType::BINDER, true, sqlstate::kInvalidSqlStatementName},
      {"missing column on join", "Binder Error: Column \"c\" does not exist on left side of join!",
       duckdb::ExceptionType::BINDER, true, sqlstate::kUndefinedColumn},
      {"missing column in from clause",
       "Binder Error: Referenced column \"x\" not found in FROM clause!", std::nullopt, true,
       sqlstate::kUndefinedColumn},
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
  const ::hyleon::common::failure::FailureReport empty = DescribeFailure(no_result);
  REQUIRE((empty.message == ::hyleon::common::failure::kNoResultMessage));
  REQUIRE((empty.sqlstate == sqlstate::kInternalError));

  const ::hyleon::common::failure::FailureReport custom =
      DescribeFailure(no_result, "no row came back");
  REQUIRE((custom.message == "no row came back"));
  REQUIRE((custom.sqlstate == sqlstate::kInternalError));

  duckdb::PreparedStatement* const no_statement = nullptr;
  const ::hyleon::common::failure::FailureReport unprepared = DescribeFailure(no_statement);
  REQUIRE((unprepared.message == ::hyleon::common::failure::kNoResultMessage));
  REQUIRE((unprepared.sqlstate == sqlstate::kInternalError));

  const ::hyleon::common::failure::FailureReport unprepared_custom =
      DescribeFailure(no_statement, "nothing was prepared");
  REQUIRE((unprepared_custom.message == "nothing was prepared"));
  REQUIRE((unprepared_custom.sqlstate == sqlstate::kInternalError));

  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  const auto failed = connection.Query("SELECT * FROM missing_relation");
  REQUIRE((failed->HasError()));
  const ::hyleon::common::failure::FailureReport report = DescribeFailure(failed.get());
  REQUIRE((report.message == failed->GetErrorObject().Message()));
  REQUIRE((report.sqlstate == sqlstate::kUndefinedTable));

  const auto prepared = connection.Prepare("SELECT * FROM missing_relation");
  REQUIRE((prepared->HasError()));
  const ::hyleon::common::failure::FailureReport prepare_report = DescribeFailure(prepared.get());
  REQUIRE((prepare_report.message == prepared->GetErrorObject().Message()));
  REQUIRE((prepare_report.sqlstate == sqlstate::kUndefinedTable));

  const duckdb::ErrorData binder_error(duckdb::ExceptionType::BINDER,
                                       "Referenced column \"x\" not found in FROM clause!");
  const ::hyleon::common::failure::FailureReport from_error = DescribeFailure(binder_error);
  REQUIRE((from_error.message == binder_error.Message()));
  REQUIRE((from_error.sqlstate == sqlstate::kUndefinedColumn));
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
       sqlstate::kDatatypeMismatch},
      {duckdb::ExceptionType::IO, "could not read the footer of the data file", sqlstate::kIoError},
      {duckdb::ExceptionType::CONSTRAINT, "the row conflicts with an existing key",
       sqlstate::kIntegrityConstraintViolation},
      {duckdb::ExceptionType::SERIALIZATION, "the table changed under this statement",
       sqlstate::kSerializationFailure},
      {duckdb::ExceptionType::INTERRUPT, "the query was interrupted from another thread",
       sqlstate::kQueryCanceled},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.message);
    REQUIRE((SqlStateForMessage(test_case.message) == sqlstate::kInternalError));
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
  const ::hyleon::common::failure::FailureReport report =
      DescribeFailure(&prepared->GetErrorObject());
  REQUIRE((report.message.find("conflict target are not referenced") != std::string::npos));
  REQUIRE((report.sqlstate == sqlstate::kDatatypeMismatch));
  REQUIRE((SqlStateForMessage(report.message) == sqlstate::kDatatypeMismatch));

  const std::string rewritten =
      "ON CONFLICT needs the conflict columns on a Lance table: write ON CONFLICT (id) DO "
      "UPDATE ... or ON CONFLICT (id) DO NOTHING, which the server runs as MERGE INTO";
  REQUIRE((SqlStateForMessage(rewritten) == sqlstate::kInternalError));
}

TEST_CASE("an error that is not a std::exception is reported with the fallback message",
          "[pgwire_errors]") {
  struct UndescribedThrown {};
  ::hyleon::common::failure::FailureReport described;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    described = DescribeCurrentException("the operation could not be described");
  }
  REQUIRE((described.message == "the operation could not be described"));
  REQUIRE((described.sqlstate == sqlstate::kInternalError));

  ::hyleon::common::failure::FailureReport named;
  try {
    throw 7;
  } catch (...) {
    named = DescribeCurrentException("a thrown integer");
  }
  REQUIRE((named.message == "a thrown integer"));
  REQUIRE((named.sqlstate == sqlstate::kInternalError));
}

TEST_CASE("a caught error keeps its text when the handler describes it", "[pgwire_errors]") {
  struct UndescribedThrown {};
  ::hyleon::common::failure::FailureReport described;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    described = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((described.message == "the caught operation has no description"));
  REQUIRE((described.sqlstate == sqlstate::kInternalError));

  ::hyleon::common::failure::FailureReport typed;
  try {
    throw duckdb::ConstraintException("Violates UNIQUE constraint: events.id");
  } catch (...) {
    typed = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((typed.message == "Constraint Error: Violates UNIQUE constraint: events.id"));
  REQUIRE((typed.sqlstate == sqlstate::kUniqueViolation));

  ::hyleon::common::failure::FailureReport plain;
  try {
    throw std::runtime_error("the connection went away");
  } catch (...) {
    plain = DescribeCaughtException("the caught operation has no description");
  }
  REQUIRE((plain.message == "the connection went away"));
  REQUIRE((plain.sqlstate == SqlStateForMessage("the connection went away")));
}

TEST_CASE("the two caught-error entries describe the same error the same way", "[pgwire_errors]") {
  ::hyleon::common::failure::FailureReport caught;
  try {
    throw duckdb::SerializationException("the table changed under this statement");
  } catch (...) {
    caught = DescribeCaughtException("fallback");
  }
  ::hyleon::common::failure::FailureReport current;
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
      {duckdb::ExceptionType::CONSTRAINT, "Violates UNIQUE constraint", sqlstate::kUniqueViolation},
      {duckdb::ExceptionType::SERIALIZATION, "the table changed under this statement",
       sqlstate::kSerializationFailure},
      {duckdb::ExceptionType::PERMISSION, "Cannot update a view", sqlstate::kInsufficientPrivilege},
      {duckdb::ExceptionType::NOT_IMPLEMENTED, "this capability is not implemented",
       sqlstate::kFeatureNotSupported},
      {duckdb::ExceptionType::INTERRUPT, "the query was interrupted from another thread",
       sqlstate::kQueryCanceled},
      {duckdb::ExceptionType::OUT_OF_MEMORY, "the query ran out of memory", sqlstate::kOutOfMemory},
  }};
  for (const auto& test_case : kCases) {
    INFO(test_case.message);
    const ::hyleon::common::failure::FailureReport report =
        DescribeFailure(duckdb::Exception(test_case.type, test_case.message));
    REQUIRE((report.sqlstate == test_case.expected));
    REQUIRE((report.sqlstate ==
             DescribeFailure(duckdb::ErrorData(test_case.type, test_case.message)).sqlstate));
  }
}

TEST_CASE("a plain std::exception keeps its own message and reports an internal error",
          "[pgwire_errors]") {
  const std::runtime_error error("unrelated");
  const ::hyleon::common::failure::FailureReport report = DescribeFailure(error);
  REQUIRE((report.message == "unrelated"));
  REQUIRE((report.sqlstate == sqlstate::kInternalError));
}

TEST_CASE("a failure report copies its message and sqlstate", "[pgwire_errors]") {
  const ::hyleon::common::failure::FailureReport original{"message", "42P01"};
  REQUIRE((::hyleon::common::failure::FailureReport(original).message == original.message));
  REQUIRE((::hyleon::common::failure::FailureReport(original).sqlstate == original.sqlstate));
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
       sqlstate::kUniqueViolation},
      {"unique violation, older libpq text",
       "metadata: statement failed: duplicate key value violates unique constraint "
       "\"hyleon_catalog_name_key\"",
       sqlstate::kUniqueViolation},
      {"foreign key violation",
       "metadata: cannot drop table: insert or update on table "
       "\"hyleon_table\" violates foreign key constraint \"hyleon_table_schema_id_fkey\"",
       sqlstate::kForeignKeyViolation},
      {"check violation",
       "metadata: cannot write statistics: new row for relation "
       "\"hyleon_metadata_version\" violates check constraint \"hyleon_metadata_version_id_check\"",
       sqlstate::kCheckViolation},
      {"object already exists",
       "metadata: cannot create schema: relation \"hyleon_schema\" "
       "already exists",
       sqlstate::kDuplicateObject},
      {"schema already exists",
       "metadata: cannot create schema: schema with name \"analytics\" "
       "already exists",
       sqlstate::kDuplicateSchema},
      {"object does not exist",
       "metadata: statement failed: relation \"hyleon_table\" "
       "does not exist",
       sqlstate::kUndefinedObject},
      {"file missing",
       "metadata: statement failed: could not open file \"base/hyleon.duckdb\": "
       "No such file or directory",
       sqlstate::kUndefinedFile},
      {"connection refused",
       "metadata: cannot connect to PostgreSQL: could not connect to "
       "server: Connection refused",
       sqlstate::kSystemError},
      {"non numeric text",
       "metadata: column \"id\" holds a value that is not an integer: "
       "\"not-a-number\"",
       sqlstate::kInvalidTextRepresentation},
      {"schema too new",
       "metadata: the registry records a schema version that is newer than "
       "this build: schema version 7 is newer than version 5",
       sqlstate::kObjectNotInPrerequisiteState},
      {"commit failed",
       "metadata: cannot commit the metadata transaction: current transaction "
       "is aborted",
       sqlstate::kSerializationFailure},
      {"unclassified text",
       "metadata: the catalog carries a declaration this build does not "
       "know",
       sqlstate::kInternalError},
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
    {duckdb::ExceptionType::INVALID, sqlstate::kInternalError},
    {duckdb::ExceptionType::OUT_OF_RANGE, sqlstate::kInvalidTextRepresentation},
    {duckdb::ExceptionType::CONVERSION, sqlstate::kInvalidTextRepresentation},
    {duckdb::ExceptionType::UNKNOWN_TYPE, sqlstate::kDatatypeMismatch},
    {duckdb::ExceptionType::DECIMAL, sqlstate::kInvalidParameterValue},
    {duckdb::ExceptionType::MISMATCH_TYPE, sqlstate::kDatatypeMismatch},
    {duckdb::ExceptionType::DIVIDE_BY_ZERO, sqlstate::kInvalidTextRepresentation},
    {duckdb::ExceptionType::OBJECT_SIZE, sqlstate::kInvalidParameterValue},
    {duckdb::ExceptionType::INVALID_TYPE, sqlstate::kInvalidTextRepresentation},
    {duckdb::ExceptionType::SERIALIZATION, sqlstate::kSerializationFailure},
    {duckdb::ExceptionType::TRANSACTION, sqlstate::kInvalidParameterValue},
    {duckdb::ExceptionType::NOT_IMPLEMENTED, sqlstate::kFeatureNotSupported},
    {duckdb::ExceptionType::EXPRESSION, sqlstate::kSystemError},
    {duckdb::ExceptionType::CATALOG, sqlstate::kUndefinedTable},
    {duckdb::ExceptionType::PARSER, sqlstate::kSyntaxError},
    {duckdb::ExceptionType::PLANNER, sqlstate::kSystemError},
    {duckdb::ExceptionType::SCHEDULER, sqlstate::kSystemError},
    {duckdb::ExceptionType::EXECUTOR, sqlstate::kSystemError},
    {duckdb::ExceptionType::CONSTRAINT, sqlstate::kIntegrityConstraintViolation},
    {duckdb::ExceptionType::INDEX, sqlstate::kSystemError},
    {duckdb::ExceptionType::STAT, sqlstate::kSystemError},
    {duckdb::ExceptionType::CONNECTION, sqlstate::kConnectionFailure},
    {duckdb::ExceptionType::SYNTAX, sqlstate::kSyntaxError},
    {duckdb::ExceptionType::SETTINGS, sqlstate::kInvalidParameterValue},
    {duckdb::ExceptionType::BINDER, sqlstate::kDatatypeMismatch},
    {duckdb::ExceptionType::NETWORK, sqlstate::kIoError},
    {duckdb::ExceptionType::OPTIMIZER, sqlstate::kSystemError},
    {duckdb::ExceptionType::NULL_POINTER, sqlstate::kInternalError},
    {duckdb::ExceptionType::IO, sqlstate::kIoError},
    {duckdb::ExceptionType::INTERRUPT, sqlstate::kQueryCanceled},
    {duckdb::ExceptionType::FATAL, sqlstate::kInternalError},
    {duckdb::ExceptionType::INTERNAL, sqlstate::kInternalError},
    {duckdb::ExceptionType::INVALID_INPUT, sqlstate::kInvalidTextRepresentation},
    {duckdb::ExceptionType::OUT_OF_MEMORY, sqlstate::kOutOfMemory},
    {duckdb::ExceptionType::PERMISSION, sqlstate::kInsufficientPrivilege},
    {duckdb::ExceptionType::PARAMETER_NOT_RESOLVED, sqlstate::kIndeterminateDatatype},
    {duckdb::ExceptionType::PARAMETER_NOT_ALLOWED, sqlstate::kFeatureNotSupported},
    {duckdb::ExceptionType::DEPENDENCY, sqlstate::kFeatureNotSupported},
    {duckdb::ExceptionType::HTTP, sqlstate::kIoError},
    {duckdb::ExceptionType::MISSING_EXTENSION, sqlstate::kFeatureNotSupported},
    {duckdb::ExceptionType::AUTOLOAD, sqlstate::kFeatureNotSupported},
    {duckdb::ExceptionType::SEQUENCE, sqlstate::kObjectNotInPrerequisiteState},
    {duckdb::ExceptionType::INVALID_CONFIGURATION, sqlstate::kInvalidParameterValue},
    {duckdb::ExceptionType::DATA_CORRUPTION, sqlstate::kDataCorrupted},
    {duckdb::ExceptionType::RESOURCE_IN_USE, sqlstate::kObjectInUse},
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
           sqlstate::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE, "interval value is out of range") ==
           sqlstate::kDatetimeFieldOverflow));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE, "Date out of range: 100009999-12-31") ==
           sqlstate::kDatetimeFieldOverflow));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775808' to INT64") ==
           sqlstate::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INVALID_INPUT,
                       "Casting value \"99999999999999999999.0\" to type DECIMAL(4,0) failed: "
                       "value is out of range!") == sqlstate::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string 'not-a-number' to INT64") ==
           sqlstate::kInvalidTextRepresentation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "The value is too long to fit into type BLOB(3)") ==
           sqlstate::kStringDataRightTruncation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Overflow in multiplication of INT32 (2921939 * 1000000000)!") ==
           sqlstate::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OUT_OF_RANGE,
                       "Overflow in repeated aggregate state combine") ==
           sqlstate::kNumericValueOutOfRange));
}

TEST_CASE("a value that only overflows the signed bound is out of range", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775807' to INT64") ==
           sqlstate::kInvalidTextRepresentation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '9223372036854775808' to INT64") ==
           sqlstate::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '-9223372036854775808' to INT64") ==
           sqlstate::kInvalidTextRepresentation));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '-9223372036854775809' to INT64") ==
           sqlstate::kNumericValueOutOfRange));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION,
                       "Could not convert string '2147483648' to INT32") ==
           sqlstate::kNumericValueOutOfRange));
}

TEST_CASE("a user level type problem is told apart from a system error", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::UNKNOWN_TYPE, "Could not resolve type foo") ==
           sqlstate::kDatatypeMismatch));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::UNKNOWN_TYPE, "Could not resolve type foo") !=
           sqlstate::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::STAT,
                       "Statistics for column \"payload\" are not available") ==
           sqlstate::kUndefinedColumn));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::STAT,
                       "Statistics for column \"payload\" are not available") !=
           sqlstate::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::EXPRESSION,
                       "Expression Error: unknown scalar function") == sqlstate::kSystemError));
  REQUIRE(
      (SqlStateFor(duckdb::ExceptionType::PLANNER, "unable to plan") == sqlstate::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::EXECUTOR, "unable to execute") ==
           sqlstate::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::OPTIMIZER, "unable to optimize") ==
           sqlstate::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INDEX, "unable to build the index") ==
           sqlstate::kSystemError));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::SCHEDULER, "unable to schedule the task") ==
           sqlstate::kSystemError));
}

TEST_CASE("an exception type the table never learned about is a safe internal error",
          "[pgwire_errors]") {
  const int beyond_the_enum = std::stoi("200");
  const auto unknown = static_cast<duckdb::ExceptionType>(beyond_the_enum);
  REQUIRE((SqlStateFor(unknown, "some future duckdb failure") == sqlstate::kInternalError));
  const int also_beyond_the_enum = std::stoi("255");
  const auto also_unknown = static_cast<duckdb::ExceptionType>(also_beyond_the_enum);
  REQUIRE((SqlStateFor(also_unknown, "another") == sqlstate::kInternalError));
}

TEST_CASE("a division by zero keeps one class on every path that reports it", "[pgwire_errors]") {
  REQUIRE((SqlStateFor(duckdb::ExceptionType::DIVIDE_BY_ZERO, "division by zero") ==
           sqlstate::kDivisionByZero));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::CONVERSION, "division by zero") ==
           sqlstate::kDivisionByZero));
  REQUIRE((SqlStateFor(duckdb::ExceptionType::INVALID_INPUT, "Division by zero!") ==
           sqlstate::kDivisionByZero));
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
       R"(Violates foreign key constraint "fk_child")", sqlstate::kForeignKeyViolation},
      {"check constraint", duckdb::ExceptionType::CONSTRAINT,
       R"(CHECK constraint failed on table "child")", sqlstate::kCheckViolation},
      {"nested begin", duckdb::ExceptionType::TRANSACTION,
       "cannot start a transaction within a transaction", sqlstate::kActiveSqlTransaction},
      {"commit without a transaction", duckdb::ExceptionType::TRANSACTION,
       "cannot commit - no transaction is active", sqlstate::kNoActiveSqlTransaction},
      {"ambiguous column", duckdb::ExceptionType::BINDER,
       R"(Ambiguous reference to column name "id" (use: "t.id" or "u.id"))",
       sqlstate::kAmbiguousColumn},
      {"missing file", duckdb::ExceptionType::IO,
       R"(Cannot open file "missing.csv": No such file or directory)", sqlstate::kUndefinedFile},
      {"connection", duckdb::ExceptionType::CONNECTION, "the connection is gone",
       sqlstate::kConnectionFailure},
      {"sequence at its maximum", duckdb::ExceptionType::SEQUENCE,
       R"(nextval: reached maximum value of sequence "s" (3))", sqlstate::kSequenceLimitExceeded},
      {"sequence not yet used", duckdb::ExceptionType::SEQUENCE,
       "currval: sequence is not yet defined in this session",
       sqlstate::kObjectNotInPrerequisiteState},
      {"object in use", duckdb::ExceptionType::RESOURCE_IN_USE,
       R"(Cannot open database "db" because it is already open)", sqlstate::kObjectInUse},
      {"data corruption", duckdb::ExceptionType::DATA_CORRUPTION, "invalid validity mask",
       sqlstate::kDataCorrupted},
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
        ::hyleon::common::failure::RethrowIfFatal(caught);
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
      REQUIRE(::hyleon::common::failure::IsFatalException(thrown));
      requires_rethrow(thrown, "out of memory");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const ::hyleon::common::failure::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == sqlstate::kOutOfMemory));
        REQUIRE((described.message.find("the query ran out of memory") != std::string::npos));
        ::hyleon::common::failure::FailureReport caught_report;
        try {
          std::rethrow_exception(thrown);
        } catch (...) {
          caught_report = DescribeCaughtException("fallback");
        }
        REQUIRE((caught_report.sqlstate == sqlstate::kOutOfMemory));
        REQUIRE((caught_report.message == described.message));
      }
    }
  }
  {
    try {
      throw duckdb::InterruptException();
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::failure::IsFatalException(thrown));
      requires_rethrow(thrown, "interrupt");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        REQUIRE((DescribeFailure(caught).sqlstate == sqlstate::kQueryCanceled));
      }
    }
  }
  {
    try {
      throw duckdb::IOException("IO Error: Could not write to file: disk quota exceeded");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::failure::IsFatalException(
          thrown, ::hyleon::common::failure::FailureGranularity::Protocol));
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        REQUIRE((DescribeFailure(caught).sqlstate != sqlstate::kInternalError));
      }
    }
  }
  {
    try {
      throw duckdb::FatalException("a fatal engine failure");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::failure::IsFatalException(thrown));
      requires_rethrow(thrown, "fatal");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const ::hyleon::common::failure::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == sqlstate::kInternalError));
        REQUIRE((described.message.find("a fatal engine failure") != std::string::npos));
      }
    }
  }
  {
    try {
      throw duckdb::InternalException("an internal engine failure");
    } catch (...) {
      const auto thrown = std::current_exception();
      REQUIRE(::hyleon::common::failure::IsFatalException(thrown));
      requires_rethrow(thrown, "internal");
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& caught) {
        const ::hyleon::common::failure::FailureReport described = DescribeFailure(caught);
        REQUIRE((described.sqlstate == sqlstate::kInternalError));
        REQUIRE((described.message.find("an internal engine failure") != std::string::npos));
      }
    }
  }
  {
    const auto thrown = thrown_out_of_memory();
    REQUIRE(::hyleon::common::failure::IsFatalException(thrown));
    requires_rethrow(thrown, "bad_alloc");
    try {
      std::rethrow_exception(thrown);
    } catch (const std::exception& caught) {
      const ::hyleon::common::failure::FailureReport described = DescribeFailure(caught);
      REQUIRE((described.sqlstate == sqlstate::kOutOfMemory));
      REQUIRE(!described.message.empty());
      ::hyleon::common::failure::FailureReport caught_report;
      try {
        std::rethrow_exception(thrown);
      } catch (...) {
        caught_report = DescribeCaughtException("fallback");
      }
      REQUIRE((caught_report.sqlstate == sqlstate::kOutOfMemory));
    }
  }
  REQUIRE_FALSE(::hyleon::common::failure::IsFatalException(nullptr));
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
      sqlstate::kUniqueViolation,
      sqlstate::kSyntaxError,
      SqlStateForMessage("the connection went away"),
  }};
  for (std::size_t index = 0; index < kOrdinary.size(); index++) {
    INFO(kExpected.at(index));
    REQUIRE_FALSE(::hyleon::common::failure::IsFatalException(kOrdinary.at(index)));
    bool rethrown = false;
    ::hyleon::common::failure::FailureReport described;
    try {
      std::rethrow_exception(kOrdinary.at(index));
    } catch (const std::exception& caught) {
      try {
        ::hyleon::common::failure::RethrowIfFatal(caught);
      } catch (...) {
        rethrown = true;
      }
      REQUIRE_FALSE(rethrown);
      described = DescribeFailure(caught);
    }
    REQUIRE((described.sqlstate == kExpected.at(index)));
  }

  bool rethrown = true;
  ::hyleon::common::failure::FailureReport undescribed;
  try {
    throw OrdinaryThrown{};
  } catch (...) {
    REQUIRE_FALSE(::hyleon::common::failure::IsFatalException(std::current_exception()));
    try {
      throw;
    } catch (...) {
      rethrown = false;
    }
    undescribed = DescribeCaughtException("the operation could not be described");
  }
  REQUIRE_FALSE(rethrown);
  REQUIRE((undescribed.message == "the operation could not be described"));
  REQUIRE((undescribed.sqlstate == sqlstate::kInternalError));
}

namespace {

using ::hyleon::common::failure::FailureGranularity;

template <class FN>
bool RethrownAt(FN&& raise, FailureGranularity scope) {
  try {
    std::forward<FN>(raise)();
  } catch (const std::exception& error) {
    try {
      ::hyleon::common::failure::RethrowIfFatal(error, scope);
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
  REQUIRE(
      (::hyleon::common::failure::GranularityFor(lock_conflict) == FailureGranularity::Protocol));
}

TEST_CASE("a lock conflict io failure is translated instead of rethrown", "[pgwire_errors]") {
  const duckdb::IOException lock_conflict(
      "Cannot open file \"x\": the file is locked by another process");
  REQUIRE_NOTHROW(::hyleon::common::failure::RethrowIfFatal(lock_conflict));
  REQUIRE((DescribeFailure(lock_conflict).sqlstate == sqlstate::kIoError));
}

TEST_CASE("a missing directory io failure keeps its own Postgres class", "[pgwire_errors]") {
  const duckdb::IOException missing(
      "Cannot open file \"/tmp/absent/x.lance\": No such file or directory");
  REQUIRE_NOTHROW(::hyleon::common::failure::RethrowIfFatal(missing));
  REQUIRE((DescribeFailure(missing).sqlstate == sqlstate::kUndefinedFile));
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
    REQUIRE(::hyleon::common::failure::IsFatalException(out_of_memory, scope));
    REQUIRE(::hyleon::common::failure::IsFatalException(bad_alloc, scope));
    REQUIRE(::hyleon::common::failure::IsFatalException(interrupt, scope));
    REQUIRE(::hyleon::common::failure::IsFatalException(internal, scope));
    REQUIRE(::hyleon::common::failure::IsFatalException(fatal, scope));
  }

  REQUIRE((::hyleon::common::failure::GranularityFor(interrupt) == FailureGranularity::Row));
  REQUIRE((::hyleon::common::failure::GranularityFor(fatal) == FailureGranularity::Row));
  REQUIRE((::hyleon::common::failure::GranularityFor(internal) == FailureGranularity::Process));
}
