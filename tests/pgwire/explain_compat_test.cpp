#include "pg_compat_fixture.hpp"

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "catch.hpp"
#include "hyleon/pgwire/pg_compat.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogCompatFixture;
using ::hyleon::testing::Query;
using ::hyleon::testing::Rewrite;

std::vector<std::string> ExplainedQueries() {
  return {"SELECT '{\"x\":1}'::jsonb #> '{x}'",
          "SELECT part->>'x' FROM jsonb_array_elements('[{\"x\":\"ok\"}]'::jsonb) AS part "
          "WHERE part ? 'x'",
          "WITH h AS (SELECT SUM(v)/3600.0 AS hours FROM (VALUES (275705::bigint)) t(v)) "
          "SELECT ROUND(hours::numeric,2) FROM h"};
}

std::vector<std::string> PlanPrefixes() {
  return {std::string("EXPLAIN "), std::string("EXPLAIN (FORMAT JSON) "),
          std::string("/* before */ explain /* option */ (format 'json') "),
          std::string("EXPLAIN (ANALYZE FALSE, FORMAT JSON) ")};
}

void RequirePlanExecutes(CatalogCompatFixture& fixture, const std::string& query,
                         const std::string& inner) {
  for (const auto& prefix : PlanPrefixes()) {
    const auto rewritten = Rewrite(prefix + query);
    REQUIRE((rewritten == prefix + inner));
    auto result = fixture.connection.Query(rewritten);
    INFO(rewritten);
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
    REQUIRE((result->RowCount() == 1));
    REQUIRE((Rewrite(rewritten) == rewritten));
  }
}

void RequireTimingRewrites(const std::string& query, const std::string& inner) {
  for (const char* const prefix :
       {"EXPLAIN (ANALYZE, TIMING OFF) ", "EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) "}) {
    REQUIRE((Rewrite(std::string(prefix) + query) ==
             "EXPLAIN (ANALYZE, FORMAT 'tree_notiming') " + inner));
  }
  for (const char* const timing : {"off", "false", "no", "f", "0", "FALSE"}) {
    INFO("timing: " << timing);
    REQUIRE((Rewrite(std::string("EXPLAIN (ANALYZE, TIMING ") + timing + ") " + query) ==
             "EXPLAIN (ANALYZE, FORMAT 'tree_notiming') " + inner));
  }
  for (const char* const timing : {"on", "true", "yes", "t", "1", "maybe"}) {
    INFO("timing: " << timing);
    const std::string prefix = std::string("EXPLAIN (ANALYZE, TIMING ") + timing + ") ";
    REQUIRE((Rewrite(prefix + query).find("tree_notiming") == std::string::npos));
  }
}

}

TEST_CASE("EXPLAIN plans the same JSON and numeric rewrites as a bare query",
          "[pgwire_catalog_compat][pgwire_catalog_compat_explain][explain]") {
  CatalogCompatFixture fixture;
  for (const auto& query : ExplainedQueries()) {
    const auto inner = Rewrite(query);
    REQUIRE((inner != query));
    RequirePlanExecutes(fixture, query, inner);
    RequireTimingRewrites(query, inner);
  }
}

TEST_CASE("EXPLAIN accepts TIMING ON, which DuckDB does not parse",
          "[pgwire_catalog_compat][pgwire_catalog_compat_explain][explain]") {
  CatalogCompatFixture fixture;
  Query(fixture.connection, "CREATE TABLE timing_probe AS SELECT range AS id FROM range(16)");
  for (const char* const timing : {"on", "ON", "true", "TRUE", "yes", "t", "1"}) {
    const std::string sql =
        std::string("EXPLAIN (ANALYZE, TIMING ") + timing + ") SELECT sum(id) FROM timing_probe";
    INFO("timing: " << timing);
    auto result = Query(fixture.connection, sql);
    REQUIRE((result->RowCount() == 1));
    const auto rewritten = Rewrite(sql);
    INFO(rewritten);
    REQUIRE((rewritten.find("tree_notiming") == std::string::npos));
    REQUIRE((Rewrite(rewritten) == rewritten));
  }
}

TEST_CASE("EXPLAIN preserves ANALYZE and does not execute a plain plan",
          "[pgwire_catalog_compat][pgwire_catalog_compat_explain][explain]") {
  CatalogCompatFixture fixture;
  REQUIRE((!fixture.connection.Query("CREATE SEQUENCE explain_counter")->HasError()));
  const std::string query = "SELECT nextval('explain_counter'), '{\"x\":1}'::jsonb #> '{x}'";
  REQUIRE((!fixture.connection.Query(Rewrite("EXPLAIN (FORMAT JSON) " + query))->HasError()));
  auto first = fixture.connection.Query("SELECT nextval('explain_counter')");
  REQUIRE((!first->HasError()));
  REQUIRE((first->Collection().GetValue(0, 0).ToString() == "1"));
  const auto analyzed = Rewrite("EXPLAIN ANALYZE " + query);
  REQUIRE((analyzed == "EXPLAIN ANALYZE " + Rewrite(query)));
  REQUIRE((!fixture.connection.Query(analyzed)->HasError()));
  auto third = fixture.connection.Query("SELECT nextval('explain_counter')");
  REQUIRE((!third->HasError()));
  REQUIRE((third->Collection().GetValue(0, 0).ToString() == "3"));
}

TEST_CASE("EXPLAIN keeps its scope and does not reinterpret literals or other statements",
          "[pgwire_catalog_compat][pgwire_catalog_compat_explain][explain]") {
  const std::map<std::string, std::string, std::less<>> settings = {{"application_name", "probe"}};
  const ::hyleon::pgwire::RewriteScope scope{"hyleon", &settings};
  const std::string query = "SELECT current_setting('application_name')";
  REQUIRE((::hyleon::pgwire::RewritePostgresSql("EXPLAIN (FORMAT JSON) " + query, scope) ==
           "EXPLAIN (FORMAT JSON) " + ::hyleon::pgwire::RewritePostgresSql(query, scope)));
  for (const char* const unchanged :
       {"SELECT 'EXPLAIN (FORMAT JSON) SELECT jsonb_array_elements(x)'",
        "EXPLAIN DELETE FROM records",
        "EXPLAIN (FORMAT JSON) SELECT 1; SELECT '{\"x\":1}'::jsonb #> '{x}'",
        "EXPLAIN (FORMAT JSON) EXPLAIN SELECT '{\"x\":1}'::jsonb #> '{x}'"}) {
    REQUIRE((Rewrite(unchanged) == unchanged));
  }
  const std::string commented =
      "WITH x AS (SELECT '{\"text\":\"SELECT );\"}'::jsonb AS doc) "
      "SELECT doc #> '{text}' FROM x; -- trailing SELECT";
  REQUIRE((Rewrite("EXPLAIN (FORMAT JSON) " + commented) ==
           "EXPLAIN (FORMAT JSON) " + Rewrite(commented)));
}
