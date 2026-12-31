#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "command_tag.hpp"
#include "duckdb.hpp"
#include "duckdb/common/enums/statement_type.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/statement_text.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::Deployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::Run;
using ::hyleon::testing::SessionOptionsFor;

constexpr const char* kApplicationName = "hyleon_statement_text_test";

void PrepareDeployment(Deployment& deployment) {
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS hyleon"));
}

struct StartedSession {
  explicit StartedSession(const Deployment& deployment)
      : session(deployment.database, SessionOptionsFor("hyleon")) {
    RecordingSink start_sink;
    started = session.Start(kApplicationName, start_sink);
  }

  ::hyleon::pgwire::Session session;
  bool started = false;
};

std::vector<std::string> NoticeMessages(const RecordingSink& sink) {
  std::vector<std::string> messages;
  const std::size_t count = sink.NoticeCount();
  for (std::size_t index = 0; index < count; index++) {
    messages.push_back(sink.NoticeMessageAt(index));
  }
  return messages;
}

}

TEST_CASE("a created table with a primary key reports both recorded constraints",
          "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery("CREATE TABLE notes_pk (id INTEGER PRIMARY KEY, v INTEGER UNIQUE)",
                              sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.CommandTag() == "CREATE TABLE"));
  const std::vector<std::string> messages = NoticeMessages(sink);
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0].find("the primary key of this table is recorded but not enforced") == 0));
  REQUIRE(
      (messages[1].find("a UNIQUE constraint on this table is recorded but not enforced") == 0));
}

TEST_CASE("a created table that fills from a query reports no recorded constraint",
          "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery("CREATE TABLE notes_ctas AS SELECT 1 AS id", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.NoticeCount() == 0));
}

TEST_CASE("a plain select and an insert report no recorded constraint", "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.plain (id INTEGER)"));
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink selected;
  started.session.SimpleQuery("SELECT * FROM hyleon.main.plain", selected);
  REQUIRE(selected.ErrorSqlState().empty());
  REQUIRE((selected.NoticeCount() == 0));

  RecordingSink inserted;
  started.session.SimpleQuery("INSERT INTO hyleon.main.plain VALUES (1)", inserted);
  REQUIRE(inserted.ErrorSqlState().empty());
  REQUIRE((inserted.NoticeCount() == 0));
}

TEST_CASE("a file copy parses its syntax once and rewrites to the same bytes", "[pgwire_session]") {
  const std::string sql = "COPY notes FROM '/tmp/notes.csv' (FORMAT csv, HEADER false)";
  ::hyleon::pgwire::CopySyntax syntax;
  ::hyleon::pgwire::CopyError error;
  REQUIRE((::hyleon::pgwire::ParseCopySyntax(sql, syntax, error) ==
           ::hyleon::pgwire::CopyParseOutcome::Accepted));
  const ::hyleon::pgwire::RewriteScope scope{"hyleon"};
  REQUIRE((::hyleon::pgwire::RewritePostgresSql(sql, syntax, scope, nullptr) ==
           "COPY notes FROM '/tmp/notes.csv' (FORMAT csv, HEADER false)"));
}

TEST_CASE("a legacy file copy gets the header default from the syntax it was parsed with",
          "[pgwire_session]") {
  const std::string sql = "COPY notes FROM '/tmp/notes.csv' CSV";
  ::hyleon::pgwire::CopySyntax syntax;
  ::hyleon::pgwire::CopyError error;
  REQUIRE((::hyleon::pgwire::ParseCopySyntax(sql, syntax, error) ==
           ::hyleon::pgwire::CopyParseOutcome::Accepted));
  const ::hyleon::pgwire::RewriteScope scope{"hyleon"};
  REQUIRE((::hyleon::pgwire::RewritePostgresSql(sql, syntax, scope, nullptr) ==
           "COPY notes FROM '/tmp/notes.csv' (FORMAT 'csv', HEADER false)"));
}

TEST_CASE("a transaction keeps the state its text names", "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink begun;
  started.session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  REQUIRE((begun.CommandTag() == "BEGIN"));
  REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  RecordingSink committed;
  started.session.SimpleQuery("COMMIT", committed);
  REQUIRE(committed.ErrorSqlState().empty());
  REQUIRE((committed.CommandTag() == "COMMIT"));
  REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));

  RecordingSink restarted;
  started.session.SimpleQuery("BEGIN", restarted);
  REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  RecordingSink rolled;
  started.session.SimpleQuery("ROLLBACK", rolled);
  REQUIRE(rolled.ErrorSqlState().empty());
  REQUIRE((rolled.CommandTag() == "ROLLBACK"));
  REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("a statement view reports the leading words of the statement it was built from",
          "[pgwire_session]") {
  const ::hyleon::pgwire::StatementText with_cte(
      "WITH x AS (SELECT '(' AS c) INSERT INTO t SELECT 7 FROM x");
  REQUIRE(with_cte.FirstIs("WITH"));
  REQUIRE(with_cte.SecondIs("x"));
  REQUIRE(with_cte.DataModifyingWithCte());

  const ::hyleon::pgwire::StatementText tables(
      "CREATE OR REPLACE TEMPORARY TABLE t AS SELECT 1 AS id");
  REQUIRE(tables.FirstIs("CREATE"));
  REQUIRE(tables.CreateObjectIs("TABLE"));
  REQUIRE(tables.CreateFillsFromQuery());
  REQUIRE(tables.CreateReportsQueryTag());

  const ::hyleon::pgwire::StatementText plain("CREATE TABLE t (id INTEGER)");
  REQUIRE(plain.CreateObjectIs("TABLE"));
  REQUIRE(!plain.CreateFillsFromQuery());
  REQUIRE(!plain.CreateReportsQueryTag());

  const ::hyleon::pgwire::StatementText chained("COMMIT AND CHAIN");
  REQUIRE(chained.IsTransactionEnd());
  REQUIRE(chained.IsTransactionChain());
  REQUIRE(!chained.IsRollbackEnd());

  const ::hyleon::pgwire::StatementText savepoint_back("ROLLBACK TO SAVEPOINT one");
  REQUIRE(savepoint_back.IsRollbackToSavepoint());
  REQUIRE(!savepoint_back.IsTransactionEnd());
  REQUIRE(savepoint_back.IsRollbackEnd());

  const ::hyleon::pgwire::StatementText server_statement("DROP FUNCTION f");
  REQUIRE(server_statement.IsServerStatementWithTagOnly());
  REQUIRE(server_statement.ReturnsNoRows(duckdb::StatementType::DROP_STATEMENT));
}

TEST_CASE("a statement names its command tag from the one tag helper", "[pgwire_session]") {
  using ::hyleon::pgwire::CommandTagKind;
  using ::hyleon::pgwire::CommandTagOf;
  using ::hyleon::pgwire::InsertTag;
  using ::hyleon::pgwire::RowCountTag;
  using ::hyleon::pgwire::SelectTag;
  using ::hyleon::pgwire::SettingTag;
  using ::hyleon::pgwire::StatementCommandTag;
  using ::hyleon::pgwire::StatementText;

  REQUIRE((SelectTag(3) == "SELECT 3"));
  REQUIRE((InsertTag(4) == "INSERT 0 4"));
  REQUIRE((RowCountTag("UPDATE", 2) == "UPDATE 2"));
  REQUIRE((RowCountTag("COPY", 5) == "COPY 5"));
  REQUIRE((CommandTagOf(CommandTagKind::Begin, 0) == "BEGIN"));
  REQUIRE((CommandTagOf(CommandTagKind::Commit, 0) == "COMMIT"));
  REQUIRE((CommandTagOf(CommandTagKind::Rollback, 0) == "ROLLBACK"));
  REQUIRE((SettingTag("reset") == "RESET"));

  const StatementText select("SELECT 1");
  REQUIRE(
      (StatementCommandTag(select, duckdb::StatementType::SELECT_STATEMENT, 0, 1) == "SELECT 1"));
  const StatementText insert("INSERT INTO t VALUES (1)");
  REQUIRE(
      (StatementCommandTag(insert, duckdb::StatementType::INSERT_STATEMENT, 1, 0) == "INSERT 0 1"));
  const StatementText create_table("CREATE TABLE t (id INTEGER)");
  REQUIRE((StatementCommandTag(create_table, duckdb::StatementType::CREATE_STATEMENT, 0, 0) ==
           "CREATE TABLE"));
  const StatementText ctas("CREATE TABLE t AS SELECT 1 AS id");
  REQUIRE((StatementCommandTag(ctas, duckdb::StatementType::CREATE_STATEMENT, 0, 7) == "SELECT 7"));
  const StatementText create_function(
      "CREATE FUNCTION f() RETURNS INTEGER LANGUAGE SQL AS 'SELECT 1'");
  REQUIRE((StatementCommandTag(create_function, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "CREATE FUNCTION"));
  const StatementText drop_function("DROP FUNCTION f");
  REQUIRE((StatementCommandTag(drop_function, duckdb::StatementType::DROP_STATEMENT, 0, 0) ==
           "DROP FUNCTION"));
  const StatementText truncate("TRUNCATE TABLE t");
  REQUIRE((StatementCommandTag(truncate, duckdb::StatementType::DROP_STATEMENT, 0, 0) ==
           "TRUNCATE TABLE"));
  const StatementText with_insert("WITH x AS (SELECT 1 AS c) INSERT INTO t SELECT 2 FROM x");
  REQUIRE((StatementCommandTag(with_insert, duckdb::StatementType::SELECT_STATEMENT, 2, 99) ==
           "INSERT 0 2"));
  const StatementText explain("EXPLAIN SELECT 1");
  REQUIRE(
      (StatementCommandTag(explain, duckdb::StatementType::EXPLAIN_STATEMENT, 0, 0) == "EXPLAIN"));
  const StatementText empty("");
  REQUIRE(
      (StatementCommandTag(empty, duckdb::StatementType::SELECT_STATEMENT, 0, 0) == "SELECT 0"));
  const StatementText create_index("CREATE INDEX events_idx ON events (id)");
  REQUIRE((StatementCommandTag(create_index, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "CREATE INDEX"));
  const StatementText create_unique_index("CREATE UNIQUE INDEX events_idx ON events (id)");
  REQUIRE((StatementCommandTag(create_unique_index, duckdb::StatementType::EXTENSION_STATEMENT, 0,
                               0) == "CREATE INDEX"));
  const StatementText drop_index("DROP INDEX IF EXISTS events_idx");
  REQUIRE((StatementCommandTag(drop_index, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "DROP INDEX"));
  const StatementText create_database("CREATE DATABASE analytics LOCATION '/tmp/analytics'");
  REQUIRE((StatementCommandTag(create_database, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "CREATE DATABASE"));
  const StatementText drop_database("DROP DATABASE analytics");
  REQUIRE((StatementCommandTag(drop_database, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "DROP DATABASE"));
  const StatementText enable_mem_wal("ALTER TABLE events ENABLE MEM_WAL");
  REQUIRE((StatementCommandTag(enable_mem_wal, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "ALTER TABLE"));
  const StatementText create_table_location("CREATE TABLE events LOCATION '/tmp/events'");
  REQUIRE((StatementCommandTag(create_table_location, duckdb::StatementType::EXTENSION_STATEMENT, 0,
                               0) == "CREATE TABLE"));
  const StatementText optimize("OPTIMIZE TABLE events");
  REQUIRE((StatementCommandTag(optimize, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) ==
           "OPTIMIZE"));
  const StatementText vacuum("VACUUM TABLE events");
  REQUIRE(
      (StatementCommandTag(vacuum, duckdb::StatementType::EXTENSION_STATEMENT, 0, 0) == "VACUUM"));
}

TEST_CASE("an Hyleon parser extension statement reports its two-word command tag on a session",
          "[pgwire_session]") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon_statement_tag_extension";
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
  std::filesystem::create_directories(directory, ignored);

  const CatalogDeployment deployment;
  deployment.database->LoadStaticExtension<duckdb::HyleonExtension>();
  {
    duckdb::Connection connection(*deployment.database);
    REQUIRE(!connection.Query("SET GLOBAL hyleon_metadata_backend = 'duckdb'")->HasError());
    REQUIRE(!connection
                 .Query("SET GLOBAL hyleon_metadata_path = '" +
                        (directory / "metadata.duckdb").string() + "'")
                 ->HasError());
  }
  auto options = SessionOptionsFor("hyleon", "hyleon");
  options.grammar_extensions = {"hyleon"};
  RecordingSink start;
  auto session_owner = ::hyleon::testing::StartSession(deployment.database, std::move(options),
                                                       "hyleon_statement_tag_extension", start);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  const std::string database_sql =
      "CREATE DATABASE tag_db LOCATION '" + (directory / "lake").string() + "'";
  const std::vector<std::pair<std::string, std::string>> tagged = {
      {database_sql, "CREATE DATABASE"},
      {"CREATE TABLE tag_db.public.t (id BIGINT)", "CREATE TABLE"},
      {"CREATE INDEX tag_idx ON tag_db.public.t (id)", "CREATE INDEX"},
      {"DROP INDEX tag_idx", "DROP INDEX"},
      {"DROP TABLE tag_db.public.t", "DROP TABLE"},
      {"DROP DATABASE tag_db", "DROP DATABASE"},
  };
  for (const auto& [sql, tag] : tagged) {
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    INFO(sql << " -> " << sink.ErrorSqlState() << " " << sink.ErrorMessage());
    REQUIRE(sink.ErrorSqlState().empty());
    REQUIRE((sink.CommandTag() == tag));
  }
  std::filesystem::remove_all(directory, ignored);
}
