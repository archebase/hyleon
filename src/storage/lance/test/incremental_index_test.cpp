#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"

#include <string>
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;
using ::hyleon::testing::QueryError;

void RequireErrorContains(duckdb::Connection& connection, const std::string& sql,
                          const std::string& fragment) {
  auto error = QueryError(connection, sql);
  INFO("statement: " << sql);
  INFO("error: " << error);
  REQUIRE(!error.empty());
  REQUIRE((error.find(fragment) != std::string::npos));
}

void RequireCreateIndexSuccess(duckdb::Connection& connection, const std::string& sql,
                               const std::string& expected_mode) {
  auto result = connection.Query(sql);
  INFO("statement: " << sql);
  if (result->HasError()) {
    FAIL("statement failed: " << result->GetError());
  }
  auto rows = ::hyleon::testing::Rows(*result);
  if (result->HasError()) {
    FAIL("statement failed: " << result->GetError());
  }
  REQUIRE((result->ColumnCount() == 3));
  REQUIRE((result->ColumnName(0) == "Mode"));
  REQUIRE((result->ColumnName(1) == "Target"));
  REQUIRE((result->ColumnName(2) == "MetricsJSON"));
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0].size() == 3));
  REQUIRE((rows[0][0] == expected_mode));
  REQUIRE((rows[0][2].find("\"mode\":\"" + expected_mode + "\"") != std::string::npos));
}

}

TEST_CASE("CREATE INDEX modes mirror manifest coverage into metadata", "[incremental_index]") {
  PlanFixture fixture("incremental_index_modes");
  auto& db = fixture.Db();
  fixture.CreateCatalog("inc", "CREATE TABLE inc.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(db, "INSERT INTO inc.public.events VALUES (1, 'a'), (2, 'b')");
  Execute(db, "INSERT INTO inc.public.events VALUES (3, 'c'), (4, 'd')");

  RequireCreateIndexSuccess(db, "CREATE INDEX idx ON inc.public.events USING BTREE (id)", "create");

  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = 'idx' "
                       "AND dataset_version > 0 AND rows_indexed = 4 AND size_bytes >= 0 "
                       "AND len(uncovered_fragments) = 0") == 1));
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_table_list WHERE table_name = "
                       "'events' AND dataset_version > 0 AND len(fragments) >= 1") == 1));

  Execute(db, "INSERT INTO inc.public.events VALUES (5, 'e')");
  RequireCreateIndexSuccess(
      db,
      "CREATE INDEX idx WITH (mode = 'append') FROM (SELECT unnest(uncovered_fragments) AS "
      "fragment_id FROM test_index_list WHERE index_name = 'idx')",
      "append");
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = 'idx' "
                       "AND len(uncovered_fragments) = 0 AND rows_indexed = 5") == 1));

  RequireCreateIndexSuccess(db, "CREATE INDEX idx WITH (mode = 'append')", "append");

  RequireCreateIndexSuccess(
      db, "CREATE INDEX IF NOT EXISTS idx ON inc.public.events USING BTREE (id)", "create");
  RequireCreateIndexSuccess(
      db, "CREATE INDEX idx ON inc.public.events USING BTREE (id) WITH (replace = true)", "create");

  RequireErrorContains(db, "CREATE INDEX idx ON inc.public.events USING BTREE (id)",
                       "already exists");
  RequireErrorContains(db, "CREATE INDEX missing_idx WITH (mode = 'merge')", "does not exist");
  RequireErrorContains(db,
                       "CREATE INDEX missing ON inc.public.events USING BTREE (id) WITH (mode = "
                       "'retrain')",
                       "does not exist");
}

TEST_CASE("CREATE INDEX append with an explicit fragment query", "[incremental_index]") {
  PlanFixture fixture("incremental_index_append_from");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("inc");
  fixture.InstallIndexListViews();
  Execute(db, "COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS label UNION ALL SELECT 2, 'b') TO " +
                  fixture.Quoted("lake/events.lance") + " (FORMAT lance, mode 'overwrite')");
  Execute(db, "COPY (SELECT 3::BIGINT AS id, 'c'::VARCHAR AS label) TO " +
                  fixture.Quoted("lake/events.lance") + " (FORMAT lance, mode 'append')");
  Execute(db, "CREATE TABLE inc.public.events LOCATION " + fixture.Quoted("lake/events.lance"));

  RequireCreateIndexSuccess(db,
                            "CREATE INDEX partial_idx ON inc.public.events USING BTREE (id) "
                            "WITH (mode = 'append', max_rows_per_segment = 1) FROM (SELECT "
                            "unnest(fragments) AS fragment_id FROM test_table_list "
                            "WHERE table_name = 'events' ORDER BY 1 LIMIT 1)",
                            "append");
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = 'partial_idx' "
                       "AND len(covered_fragments) >= 1 AND len(uncovered_fragments) >= 1") == 1));

  RequireCreateIndexSuccess(
      db,
      "CREATE INDEX partial_idx WITH (mode = 'append') FROM (SELECT unnest(uncovered_fragments) "
      "FROM test_index_list WHERE index_name = 'partial_idx')",
      "append");
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = 'partial_idx' "
                       "AND len(uncovered_fragments) = 0 AND rows_indexed = 3") == 1));

  RequireErrorContains(
      db, "CREATE INDEX partial_idx WITH (mode = 'append') FROM (SELECT 999999::BIGINT)",
      "fragment");
  RequireErrorContains(db, "CREATE INDEX idx WITH (mode = 'merge') FROM (SELECT 1)", "FROM");
  RequireErrorContains(db,
                       "CREATE INDEX idx ON inc.public.events USING BTREE (id) WITH (mode = "
                       "'create') FROM (SELECT 1)",
                       "FROM");
}

TEST_CASE("CREATE INDEX definition doubles quotes in names and params", "[incremental_index]") {
  PlanFixture fixture("incremental_index_definition_quotes");
  auto& db = fixture.Db();
  fixture.CreateCatalog("inc", "CREATE TABLE inc.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(db, "INSERT INTO inc.public.events VALUES (1, 'a')");

  RequireCreateIndexSuccess(
      db,
      R"sql(CREATE INDEX idx ON inc.public.events USING INVERTED (label) WITH (params = '{"custom_stop_words": ["it''s"]}'))sql",
      "create");
  REQUIRE((ScalarCount(db, R"sql(SELECT count(*) FROM test_index_list
          WHERE definition =
          'CREATE INDEX "idx" ON "public"."events" USING INVERTED (label) WITH (params = ''{"custom_stop_words": ["it''''s"]}'')')sql") ==
           1));
}

TEST_CASE("CREATE INDEX rejects invalid mode option combinations", "[incremental_index]") {
  PlanFixture fixture("incremental_index_invalid_options");
  auto& db = fixture.Db();
  fixture.CreateCatalog("inc", "CREATE TABLE inc.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(db, "INSERT INTO inc.public.events VALUES (1, 'a')");

  RequireErrorContains(db,
                       "CREATE INDEX idx ON inc.public.events USING BTREE (id) WITH (mode = "
                       "'append', replace = true)",
                       "replace");
  RequireErrorContains(db,
                       "CREATE INDEX idx ON inc.public.events USING BTREE (id) WITH (mode = "
                       "'create', replace = 'maybe')",
                       "boolean");
  RequireErrorContains(db,
                       "CREATE INDEX idx ON inc.public.events USING BTREE (id) WITH (mode = "
                       "'merge', train = false)",
                       "train");
  RequireErrorContains(db,
                       "CREATE INDEX idx ON inc.public.events USING BTREE (id) WITH (mode = "
                       "'create', replace = true, params = '{}', zone_size = 2)",
                       "params");
  RequireErrorContains(db, "OPTIMIZE INDEX idx WITH (mode = 'merge')", "OPTIMIZE INDEX");
}

TEST_CASE("CREATE INDEX refuses a target that is not a Lance table", "[incremental_index]") {
  PlanFixture fixture("incremental_index_non_lance_target");
  auto& db = fixture.Db();
  fixture.CreateCatalog("inc", "CREATE TABLE inc.public.events (id BIGINT)");
  fixture.InstallIndexListViews();
  Execute(db, "INSERT INTO inc.public.events VALUES (1)");
  Execute(db, "CREATE VIEW inc.public.event_view AS SELECT 1 AS id");
  Execute(db, "CREATE TABLE memory.main.plain_events (id BIGINT)");

  RequireErrorContains(db, "CREATE INDEX view_idx ON inc.public.event_view (id)",
                       "only supports tables backed by Lance");
  RequireErrorContains(db, "CREATE INDEX plain_idx ON memory.main.plain_events (id)",
                       "only supports tables backed by Lance");
  REQUIRE((QueryError(db, "CREATE INDEX view_idx ON inc.public.event_view (id)").find("INTERNAL") ==
           std::string::npos));

  RequireCreateIndexSuccess(db, "CREATE INDEX idx ON inc.public.events USING BTREE (id)", "create");
}

TEST_CASE("NormalizeLanceIndexType folds every spelling to one canonical name",
          "[incremental_index]") {
  REQUIRE((duckdb::hyleon::storage::lance::index::NormalizeLanceIndexType(" art ") == "BTREE"));
  REQUIRE((duckdb::hyleon::storage::lance::index::NormalizeLanceIndexType("ART") == "BTREE"));
  REQUIRE((duckdb::hyleon::storage::lance::index::NormalizeLanceIndexType("b-tree") == "B_TREE"));
  REQUIRE((duckdb::hyleon::storage::lance::index::NormalizeLanceIndexType("inverted index") ==
           "INVERTED_INDEX"));
  REQUIRE((duckdb::hyleon::storage::lance::index::NormalizeLanceIndexType("ivf-pq") == "IVF_PQ"));
  REQUIRE(duckdb::hyleon::storage::lance::index::NormalizeLanceIndexType("").empty());
}

TEST_CASE("CREATE INDEX stores one canonical index type for every USING spelling",
          "[incremental_index]") {
  PlanFixture fixture("incremental_index_type_spellings");
  auto& db = fixture.Db();
  fixture.CreateCatalog("inc", "CREATE TABLE inc.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(db, "INSERT INTO inc.public.events VALUES (1, 'a')");

  RequireCreateIndexSuccess(db, "CREATE INDEX art_idx ON inc.public.events USING art (id)",
                            "create");
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = "
                       "'art_idx' AND index_type = 'BTREE'") == 1));

  RequireCreateIndexSuccess(db, "CREATE INDEX lower_idx ON inc.public.events USING \"btree\" (id)",
                            "create");
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = "
                       "'lower_idx' AND index_type = 'BTREE'") == 1));

  RequireCreateIndexSuccess(
      db, "CREATE INDEX inverted_idx ON inc.public.events USING \"inverted\" (label)", "create");
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM test_index_list WHERE index_name = "
                       "'inverted_idx' AND index_type = 'INVERTED'") == 1));
}
