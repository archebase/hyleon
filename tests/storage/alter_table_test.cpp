#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

#include "catch.hpp"

#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"

using namespace ::hyleon::testing;

namespace {

using duckdb::Connection;
using ::hyleon::testing::PlanFixture;
using ::hyleon::testing::Scalar;

std::string ColumnsOf(Connection& connection) {
  return Scalar(connection,
                "SELECT string_agg(column_name, ',' ORDER BY column_index) FROM duckdb_columns() "
                "WHERE database_name = 'alter_db' AND schema_name = 'public' AND table_name = 't'");
}

std::string TypeOf(Connection& connection, const std::string& column) {
  return Scalar(connection,
                "SELECT data_type FROM duckdb_columns() WHERE database_name = 'alter_db' "
                "AND schema_name = 'public' AND table_name = 't' AND column_name = '" +
                    column + "'");
}

int64_t VersionsOf(Connection& connection, const std::filesystem::path& dataset) {
  return std::stoll(Scalar(connection, "SELECT count(*) FROM glob('" +
                                           (dataset / "_versions").string() + "/*.manifest')"));
}

}

TEST_CASE("ADD COLUMN IF NOT EXISTS adds a missing column exactly once", "[alter_table]") {
  PlanFixture fixture("alter_table_add_missing");
  auto& db = fixture.Db();
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (1), (2)");
  const auto dataset = fixture.Path("lake/t.lance");

  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN IF NOT EXISTS extra DOUBLE");
  REQUIRE((ColumnsOf(db) == "id,extra"));

  const auto versions = VersionsOf(db, dataset);
  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN IF NOT EXISTS extra DOUBLE");
  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN IF NOT EXISTS extra DOUBLE DEFAULT 7.5");

  REQUIRE((ColumnsOf(db) == "id,extra"));
  REQUIRE((TypeOf(db, "extra") == "DOUBLE"));
  REQUIRE((VersionsOf(db, dataset) == versions));
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(id) FROM alter_db.public.t") == "2|3"));
}

TEST_CASE("ADD COLUMN IF NOT EXISTS keeps an existing column and its data", "[alter_table]") {
  PlanFixture fixture("alter_table_column_present");
  auto& db = fixture.Db();
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (1), (2)");
  const auto dataset = fixture.Path("lake/t.lance");

  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN extra DOUBLE");
  const auto versions = VersionsOf(db, dataset);

  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN IF NOT EXISTS extra VARCHAR");
  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN IF NOT EXISTS id DOUBLE DEFAULT 9");

  REQUIRE((ColumnsOf(db) == "id,extra"));
  REQUIRE((TypeOf(db, "extra") == "DOUBLE"));
  REQUIRE((TypeOf(db, "id") == "BIGINT"));
  REQUIRE((VersionsOf(db, dataset) == versions));
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(id) FROM alter_db.public.t") == "2|3"));
}

TEST_CASE("ADD COLUMN without IF NOT EXISTS still refuses an existing column", "[alter_table]") {
  PlanFixture fixture("alter_table_plain_repeat");
  auto& db = fixture.Db();
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (1), (2)");
  const auto dataset = fixture.Path("lake/t.lance");

  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN extra DOUBLE");
  const auto versions = VersionsOf(db, dataset);

  const auto error =
      ExecuteExpectError(db, "ALTER TABLE alter_db.public.t ADD COLUMN extra DOUBLE");
  REQUIRE((error.find("already exists") != std::string::npos));

  REQUIRE((ColumnsOf(db) == "id,extra"));
  REQUIRE((VersionsOf(db, dataset) == versions));
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(id) FROM alter_db.public.t") == "2|3"));
}

TEST_CASE("ADD COLUMN with a DEFAULT keeps the default after the catalog is reopened",
          "[alter_table]") {
  PlanFixture fixture("alter_table_add_default_reopen");
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT)");
  Execute(fixture.Db(), "INSERT INTO alter_db.public.t VALUES (1), (2)");
  Execute(fixture.Db(), "ALTER TABLE alter_db.public.t ADD COLUMN extra DOUBLE DEFAULT 7.5");

  fixture.Reopen();
  auto& db = fixture.Db();
  Execute(db, "ATTACH " + SqlLiteral(fixture.Path("lake")) + " AS alter_db (TYPE LANCE)");

  REQUIRE((ColumnsOf(db) == "id,extra"));
  Execute(db, "INSERT INTO alter_db.public.t (id) VALUES (3)");
  REQUIRE((Scalar(db, "SELECT extra FROM alter_db.public.t WHERE id = 3") == "7.5"));
}

TEST_CASE("CREATE TABLE with a DEFAULT and NOT NULL keeps both after the catalog is reopened",
          "[alter_table]") {
  PlanFixture fixture("alter_table_create_reopen");
  fixture.CreateCatalog(
      "alter_db", "CREATE TABLE alter_db.public.t (id BIGINT, shown DOUBLE NOT NULL DEFAULT 2.5)");
  Execute(fixture.Db(), "INSERT INTO alter_db.public.t (id) VALUES (1)");
  REQUIRE((Scalar(fixture.Db(), "SELECT shown FROM alter_db.public.t") == "2.5"));

  fixture.Reopen();
  auto& db = fixture.Db();
  Execute(db, "ATTACH " + SqlLiteral(fixture.Path("lake")) + " AS alter_db (TYPE LANCE)");

  REQUIRE(
      (Scalar(db,
              "SELECT is_nullable FROM duckdb_columns() WHERE database_name = 'alter_db' AND "
              "schema_name = 'public' AND table_name = 't' AND column_name = 'shown'") == "false"));
  Execute(db, "INSERT INTO alter_db.public.t (id) VALUES (2)");
  REQUIRE((Scalar(db, "SELECT shown FROM alter_db.public.t WHERE id = 2") == "2.5"));
  const auto error = ExecuteExpectError(db, "INSERT INTO alter_db.public.t VALUES (3, NULL)");
  REQUIRE((error.find("marked non-null") != std::string::npos));
}

TEST_CASE("a table and a column comment are readable through the catalog after they are set",
          "[alter_table]") {
  PlanFixture fixture("alter_table_comment_reopen");
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT, note VARCHAR)");
  Execute(fixture.Db(), "COMMENT ON TABLE alter_db.public.t IS 'table comment'");
  Execute(fixture.Db(), "COMMENT ON COLUMN alter_db.public.t.note IS 'column comment'");

  REQUIRE((Scalar(fixture.Db(),
                  "SELECT comment FROM duckdb_tables() WHERE database_name = 'alter_db' AND "
                  "table_name = 't'") == "table comment"));
  REQUIRE((Scalar(fixture.Db(),
                  "SELECT comment FROM duckdb_columns() WHERE database_name = 'alter_db' AND "
                  "table_name = 't' AND column_name = 'note'") == "column comment"));
  REQUIRE((Scalar(fixture.Db(),
                  "SELECT comment FROM duckdb_columns() WHERE database_name = 'alter_db' AND "
                  "table_name = 't' AND column_name = 'id'") == "NULL"));
}

TEST_CASE("comments and defaults with tabs and newlines survive metadata reload", "[alter_table]") {
  PlanFixture fixture("alter_table_metadata_text");
  fixture.CreateCatalog(
      "alter_db",
      "CREATE TABLE alter_db.public.t (id BIGINT, note VARCHAR DEFAULT 'line1\nline2')");
  Execute(fixture.Db(), "INSERT INTO alter_db.public.t (id) VALUES (1)");
  REQUIRE((Scalar(fixture.Db(),
                  "SELECT note = 'line1\nline2' FROM alter_db.public.t WHERE "
                  "id = 1") == "true"));
  Execute(fixture.Db(), "ALTER TABLE alter_db.public.t ADD COLUMN extra VARCHAR DEFAULT 'x\ny'");
  Execute(fixture.Db(), "INSERT INTO alter_db.public.t (id) VALUES (2)");
  REQUIRE((Scalar(fixture.Db(), "SELECT extra = 'x\ny' FROM alter_db.public.t WHERE id = 2") ==
           "true"));
  Execute(fixture.Db(), "COMMENT ON TABLE alter_db.public.t IS 'table\tcomment\nsecond'");
  Execute(fixture.Db(), "COMMENT ON COLUMN alter_db.public.t.note IS 'column\tcomment\nsecond'");
  const auto before_table_comment =
      Scalar(fixture.Db(),
             "SELECT comment FROM duckdb_tables() WHERE database_name = 'alter_db' "
             "AND table_name = 't'");
  REQUIRE((before_table_comment == "table\tcomment\nsecond"));
  REQUIRE((Scalar(fixture.Db(),
                  "SELECT comment FROM duckdb_columns() WHERE database_name = 'alter_db' AND "
                  "table_name = 't' AND column_name = 'note'") == "column\tcomment\nsecond"));

  fixture.Reopen();
  auto& db = fixture.Db();
  Execute(db, "ATTACH " + SqlLiteral(fixture.Path("lake")) + " AS alter_db (TYPE LANCE)");
  const auto table_comment =
      Scalar(db,
             "SELECT comment FROM duckdb_tables() WHERE database_name = 'alter_db' AND "
             "table_name = 't'");
  const auto column_comment =
      Scalar(db,
             "SELECT comment FROM duckdb_columns() WHERE database_name = 'alter_db' AND "
             "table_name = 't' AND column_name = 'note'");
  REQUIRE((table_comment == "table\tcomment\nsecond"));
  REQUIRE((column_comment == "column\tcomment\nsecond"));
  Execute(db, "INSERT INTO alter_db.public.t (id) VALUES (3)");
  REQUIRE(
      (Scalar(db, "SELECT note = 'line1\nline2' FROM alter_db.public.t WHERE id = 3") == "true"));
  REQUIRE((Scalar(db, "SELECT extra = 'x\ny' FROM alter_db.public.t WHERE id = 3") == "true"));
}

TEST_CASE("a rolled back ALTER TABLE keeps the rows still living in MemWAL generations",
          "[alter_table]") {
  PlanFixture fixture("alter_table_mem_wal_rollback");
  auto& db = fixture.Db();
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT, v BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (1, 10), (2, 20)");
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "2|30"));

  Execute(db, "BEGIN TRANSACTION");
  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN tag VARCHAR");
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "2|30"));
  REQUIRE((Scalar(db, "SELECT tag FROM alter_db.public.t WHERE id = 1") == "NULL"));
  Execute(db, "ROLLBACK");

  REQUIRE((ColumnsOf(db) == "id,v"));
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "2|30"));

  Execute(db, "BEGIN TRANSACTION");
  Execute(db, "ALTER TABLE alter_db.public.t ADD COLUMN tag VARCHAR");
  Execute(db, "INSERT INTO alter_db.public.t (id, v, tag) VALUES (3, 30, 'c')");
  Execute(db, "COMMIT");

  REQUIRE((ColumnsOf(db) == "id,v,tag"));
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "3|60"));
  REQUIRE((Scalar(db, "SELECT tag FROM alter_db.public.t WHERE id = 3") == "c"));
}

TEST_CASE("an autocommit ALTER TABLE keeps another transaction's uncommitted MemWAL rows out",
          "[alter_table]") {
  PlanFixture fixture("alter_table_mem_wal_other_transaction");
  auto& db = fixture.Db();
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT, v BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (1, 10)");
  auto peer = fixture.PeerConnection();

  Execute(db, "BEGIN TRANSACTION");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (2, 20)");
  REQUIRE((Scalar(peer, "SELECT count(*) FROM alter_db.public.t") == "1"));

  Execute(peer, "ALTER TABLE alter_db.public.t ADD COLUMN tag VARCHAR");
  REQUIRE((Scalar(peer, "SELECT count(*) FROM alter_db.public.t") == "1"));
  REQUIRE((Scalar(db, "SELECT count(*) FROM alter_db.public.t") == "2"));
  Execute(db, "ROLLBACK");

  REQUIRE((Scalar(peer, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "1|10"));
  REQUIRE((Scalar(peer, "SELECT count(*) FROM alter_db.public.t") == "1"));
  Execute(peer, "INSERT INTO alter_db.public.t (id, v, tag) VALUES (3, 30, 'c')");
  REQUIRE((Scalar(peer, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "2|40"));
}

TEST_CASE("a CREATE OR REPLACE TABLE inside an explicit transaction leaves the table intact",
          "[alter_table]") {
  PlanFixture fixture("create_or_replace_explicit_transaction");
  auto& db = fixture.Db();
  fixture.CreateCatalog("alter_db", "CREATE TABLE alter_db.public.t (id BIGINT, v BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.t VALUES (1, 10), (2, 20)");

  Execute(db, "BEGIN TRANSACTION");
  const auto live_error =
      ExecuteExpectError(db, "CREATE OR REPLACE TABLE alter_db.public.t (id BIGINT)");
  REQUIRE((live_error.find("autocommit") != std::string::npos));
  Execute(db, "ROLLBACK");
  REQUIRE((ColumnsOf(db) == "id,v"));
  REQUIRE((Scalar(db, "SELECT count(*) || '|' || sum(v) FROM alter_db.public.t") == "2|30"));

  Execute(db, "CREATE TABLE alter_db.public.old (id BIGINT)");
  Execute(db, "INSERT INTO alter_db.public.old VALUES (7)");
  Execute(db, "DROP TABLE alter_db.public.old");
  Execute(db, "BEGIN TRANSACTION");
  const auto tombstone_error =
      ExecuteExpectError(db, "CREATE OR REPLACE TABLE alter_db.public.old (id BIGINT)");
  REQUIRE((tombstone_error.find("autocommit") != std::string::npos));
  Execute(db, "ROLLBACK");
  Execute(db, "RESTORE TABLE alter_db.public.old");
  REQUIRE((Scalar(db, "SELECT sum(id) FROM alter_db.public.old") == "7"));
}
