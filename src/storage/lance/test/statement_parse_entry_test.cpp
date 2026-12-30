#include "catch.hpp"

#include "duckdb.hpp"
#include "hyleon/testing/plan_fixture.hpp"

#include <exception>
#include <string>
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

bool Parses(duckdb::Connection& connection, const std::string& statement) {
  try {
    connection.ExtractStatements(statement);
    return true;
  } catch (std::exception&) {
    return false;
  }
}

std::string ParseError(duckdb::Connection& connection, const std::string& statement) {
  try {
    connection.ExtractStatements(statement);
    return {};
  } catch (std::exception& error) {
    return error.what();
  }
}

}

TEST_CASE("a Lance parse entry accepts the statement with and without a trailing terminator",
          "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry");
  auto& db = fixture.Db();

  REQUIRE(Parses(db, "OPTIMIZE public.events"));
  REQUIRE(Parses(db, "OPTIMIZE public.events;"));
  REQUIRE(Parses(db, "OPTIMIZE public.events ; ;; ;"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events WITH (target_rows_per_fragment = 64)"));
  REQUIRE(Parses(db, "VACUUM public.events"));
  REQUIRE(Parses(db, "VACUUM public.events;"));
  REQUIRE(Parses(db, "CREATE INDEX idx WITH (mode = 'merge')"));
  REQUIRE(Parses(db, "CREATE INDEX idx WITH (mode = 'append') FROM (SELECT 1)"));

  REQUIRE(Parses(db, "CREATE INDEX idx ON public.events USING BTREE (id)"));
  REQUIRE(Parses(db, "CREATE INDEX idx ON public.events USING BTREE (id);"));

  REQUIRE(Parses(db, "ANALYZE TABLE public.events"));
  REQUIRE(Parses(db, "ANALYZE TABLE public.events;"));

  REQUIRE(Parses(db, "CREATE DATABASE db LOCATION '/tmp/lance_parse_entry_db'"));
  REQUIRE(Parses(db, "CREATE DATABASE db LOCATION '/tmp/lance_parse_entry_db';"));
  REQUIRE(Parses(db,
                 "CREATE DATABASE IF NOT EXISTS db LOCATION '/tmp/lance_parse_entry_db' "
                 "WITH (READ_ONLY = true)"));

  REQUIRE(Parses(db, "DROP DATABASE db"));
  REQUIRE(Parses(db, "RESTORE DATABASE db"));
  REQUIRE(Parses(db, "RESTORE DATABASE db AS db_restored"));
  REQUIRE(Parses(db, "PURGE DATABASE db"));

  REQUIRE(Parses(db, "RESTORE SCHEMA public"));
  REQUIRE(Parses(db, "RESTORE SCHEMA public AS public_copy"));
  REQUIRE(Parses(db, "PURGE SCHEMA public"));

  REQUIRE(Parses(db, "RESTORE TABLE public.events"));
  REQUIRE(Parses(db, "RESTORE TABLE public.events AS events_copy"));
  REQUIRE(Parses(db, "PURGE TABLE public.events"));

  REQUIRE(Parses(db, "ALTER TABLE public.events SET SCHEMA staging"));
  REQUIRE(Parses(db, "ALTER TABLE public.events SET SCHEMA staging;"));
  REQUIRE(Parses(db, "ALTER TABLE public.events ADD PARTITION p_0_100 VALUES FROM (0) TO (100)"));
  REQUIRE(Parses(db, "ALTER TABLE public.events ADD PARTITION p_0_100 VALUES FROM (0) TO (100);"));
  REQUIRE(Parses(db, "ALTER TABLE public.events ENABLE MEM_WAL"));
  REQUIRE(Parses(db, "ALTER TABLE public.events ENABLE MEM_WAL;"));
}

TEST_CASE("a Lance OPTIMIZE statement accepts FRAGMENTS clauses", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_fragments");
  auto& db = fixture.Db();

  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS [12, 15, 27]"));
  REQUIRE(Parses(db, "OPTIMIZE public.events FRAGMENTS [12, 15, 27]"));
  REQUIRE(Parses(db, "OPTIMIZE '/tmp/events.lance' FRAGMENTS [12, 15, 27]"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS []"));
  REQUIRE(Parses(db,
                 "OPTIMIZE TABLE public.events FRAGMENTS [12, 15] WITH "
                 "(target_rows_per_fragment = 64)"));

  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 67108864"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes <= 67108864"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE num_rows = 100"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE num_rows >= 100"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE fragment_id > 3"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE fragment_id <> 3"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE DISK_BYTES < 67108864"));
  REQUIRE(Parses(db,
                 "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 67108864 AND "
                 "num_rows > 0"));
  REQUIRE(Parses(db,
                 "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 67108864 OR "
                 "num_rows > 0"));
  REQUIRE(Parses(db,
                 "OPTIMIZE TABLE public.events FRAGMENTS WHERE (disk_bytes < 67108864 OR "
                 "num_rows > 0) AND fragment_id = 3"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE 67108864 > disk_bytes"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE 3 = fragment_id"));
  REQUIRE(Parses(db,
                 "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 67108864 WITH "
                 "(target_rows_per_fragment = 64)"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE NOT (fragment_id = 3)"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE fragment_id IN (1, 2, 3)"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE num_rows BETWEEN 1 AND 100"));
  REQUIRE(Parses(db,
                 "OPTIMIZE TABLE public.events FRAGMENTS WHERE abs(num_rows) >= 1 AND "
                 "lower('a') = 'a'"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE events.fragment_id < 2"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 1.5"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < num_rows"));
  REQUIRE(Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes + 1 < num_rows"));
}

TEST_CASE("a Lance OPTIMIZE statement rejects malformed FRAGMENTS clauses", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_fragments_errors");
  auto& db = fixture.Db();

  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS"));
  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE"));
  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS [12, 15"));
  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS ['12']"));
  REQUIRE(!Parses(db, "OPTIMIZE FRAGMENTS [12]"));
  REQUIRE(!Parses(db, "OPTIMIZE INDEX idx FRAGMENTS [12]"));
  REQUIRE(!Parses(db, "VACUUM public.events FRAGMENTS [12]"));
  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 1 AND"));
  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS WHERE (disk_bytes < 1"));
  REQUIRE(!Parses(db,
                  "OPTIMIZE TABLE public.events FRAGMENTS WHERE disk_bytes < 1 WITH "
                  "(fragment_filter = 'x')"));
  REQUIRE(!Parses(db, "OPTIMIZE TABLE public.events FRAGMENTS [12] WITH (fragments = 2)"));

  REQUIRE(
      (ParseError(db, "OPTIMIZE TABLE public.events FRAGMENTS [12.5]").find("integer literals") !=
       std::string::npos));
}

TEST_CASE("ADD PARTITION bounds must be integer literals that fit a BIGINT",
          "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_partition_bounds");
  auto& db = fixture.Db();

  REQUIRE(Parses(db, "ALTER TABLE public.events ADD PARTITION p VALUES FROM (0) TO (100)"));
  REQUIRE(Parses(db,
                 "ALTER TABLE public.events ADD PARTITION p VALUES FROM (9223372036854775807) "
                 "TO (9223372036854775807)"));
  for (const char* const bulk :
       {"ALTER TABLE public.events ADD PARTITION p VALUES FROM (1.5) TO (100)",
        "ALTER TABLE public.events ADD PARTITION p VALUES FROM (1e5) TO (100)",
        "ALTER TABLE public.events ADD PARTITION p VALUES FROM (0) TO (100.5)",
        "ALTER TABLE public.events ADD PARTITION p VALUES FROM "
        "(9223372036854775808) TO (9223372036854775809)"}) {
    INFO(bulk);
    REQUIRE(!Parses(db, bulk));
    REQUIRE((ParseError(db, bulk).find("integer literals") != std::string::npos));
  }
}

TEST_CASE("the removed spellings no longer parse", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_removed");
  auto& db = fixture.Db();

  REQUIRE(!Parses(db, "PURGE LOCATION '/tmp/lake'"));
  REQUIRE(!Parses(db, "CREATE TABLE public.events FROM TOMBSTONE"));
  REQUIRE(!Parses(db, "DROP TABLE public.events PURGE"));
  REQUIRE(!Parses(db, "CREATE DATABASE db PATH '/tmp/lake'"));
  REQUIRE(!Parses(db, "CREATE DATABASE db READ ONLY"));
  REQUIRE(!Parses(db, "REINDEX INDEX idx ON public.events"));
  REQUIRE(!Parses(db, "OPTIMIZE INDEX idx WITH (mode = 'merge')"));
  REQUIRE(!Parses(db, "VACUUM FULL public.events"));
  REQUIRE(!Parses(db, "RESTORE DATABASE db AS other_db.copy"));
  REQUIRE(!Parses(db, "RESTORE TABLE public.events AS other_schema.events"));
}

TEST_CASE("a Lance statement is one statement per terminator", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_terminator");
  auto& db = fixture.Db();

  const auto statements = db.ExtractStatements("VACUUM public.events; SELECT 1");
  REQUIRE((statements.size() == 2));
}

TEST_CASE("a name with too many parts is rejected through one message", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_too_many_parts");
  auto& db = fixture.Db();

  for (const char* const statement :
       {"RESTORE SCHEMA a.b.c", "RESTORE SCHEMA a.b.c AS other", "RESTORE TABLE a.b.c.d",
        "PURGE SCHEMA a.b.c", "ALTER TABLE a.b.c.d ADD PARTITION p VALUES FROM (0) TO (100)",
        "ALTER TABLE a.b.c.d SET SCHEMA staging", "ALTER TABLE public.events SET SCHEMA a.b.c",
        "ALTER TABLE a.b.c.d SET LOCATION '/tmp/events.lance'",
        "ALTER TABLE a.b.c.d SWAP WITH staging.other",
        "ALTER TABLE public.events SWAP WITH a.b.c.d", "ALTER TABLE a.b.c.d ENABLE MEM_WAL"}) {
    INFO(statement);
    REQUIRE(!Parses(db, statement));
    REQUIRE((ParseError(db, statement).find("expected a name with at most") != std::string::npos));
  }

  REQUIRE(Parses(db, "RESTORE SCHEMA analytics.public"));
  REQUIRE(Parses(db, "ALTER TABLE public.events SWAP WITH staging.other"));
}
TEST_CASE("the SHOW shortcuts parse into their pg_catalog queries", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_show");
  auto& db = fixture.Db();

  REQUIRE(Parses(db, "SHOW DATABASES"));
  REQUIRE(Parses(db, "SHOW CATALOGS"));
  REQUIRE(Parses(db, "SHOW DATABASES INCLUDE DROPPED"));
  REQUIRE(Parses(db, "SHOW SCHEMAS"));
  REQUIRE(Parses(db, "SHOW SCHEMAS FROM hyleon"));
  REQUIRE(Parses(db, "SHOW TABLES"));
  REQUIRE(Parses(db, "SHOW TABLES FROM hyleon.public"));
  REQUIRE(Parses(db, "SHOW TABLES FROM hyleon.public INCLUDE DROPPED"));
  REQUIRE(Parses(db, "SHOW INDEXES FROM hyleon.public.events"));
  REQUIRE(Parses(db, "SHOW INDEXES FROM events"));
  REQUIRE(Parses(db, "SHOW CREATE TABLE hyleon.public.events"));
  REQUIRE(Parses(db, "SHOW CREATE TABLE events"));
}

TEST_CASE("the SHOW shortcuts reject the shapes they do not own", "[lance_parse_entry]") {
  PlanFixture fixture("parse_entry_show_errors");
  auto& db = fixture.Db();

  REQUIRE(!Parses(db, "SHOW INDEXES"));
  REQUIRE(!Parses(db, "SHOW TABLES FROM a.b.c"));
  REQUIRE(!Parses(db, "SHOW CREATE TABLE"));
}
