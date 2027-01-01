#include "pg_compat_fixture.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
#include "numeric_compat.hpp"
#include "numeric_quotient.hpp"

namespace {

using ::hyleon::pgwire::SqlText;
using ::hyleon::testing::CatalogCompatFixture;
using ::hyleon::testing::Rewrite;

struct NumericFixture : CatalogCompatFixture {
  void Execute(const std::string& sql) {
    auto result = connection.Query(sql);
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
  }

  duckdb::unique_ptr<duckdb::QueryResult> Query(const std::string& sql) {
    const auto rewritten = Rewrite(sql);
    INFO(rewritten);
    return connection.Query(rewritten);
  }
};

}

namespace {

void VerifyIntegratedSumQuotientCase(NumericFixture& fixture,
                                     const std::pair<std::string, std::string>& item) {
  for (const auto& filter : {std::string(), std::string(" FILTER (WHERE v IS NOT NULL)")}) {
    const std::string query = "WITH h AS (SELECT SUM(v)" + filter +
                              "/3600.0 AS hours FROM (VALUES (" + item.first +
                              "::bigint)) t(v)) "
                              "SELECT ROUND(COALESCE(h.hours,0)::numeric,2),typeof(h.hours) FROM h";
    auto result = fixture.Query(query);
    INFO(query);
    INFO((result->HasError() ? result->GetError() : Rewrite(query)));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.second));
    REQUIRE((result->Collection().GetValue(1, 0).ToString() == "DECIMAL(38,20)"));
  }
}

void VerifyIntegratedSumQuotientCases(NumericFixture& fixture) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"275705", "76.58"}, {"89", "0.02"},   {"3941", "1.09"},     {"18629", "5.17"},
      {"18", "0.01"},      {"-18", "-0.01"}, {"-275705", "-76.58"}};
  for (const auto& item : cases) {
    VerifyIntegratedSumQuotientCase(fixture, item);
  }
}

void VerifyIntegratedSumQuotientCommentIsKeptOnce(NumericFixture& fixture) {
  const std::string commented =
      "WITH h AS (SELECT SUM(v) /* kept once */ / -3600.0 AS hours "
      "FROM (VALUES (275705::bigint)) t(v)) SELECT ROUND(hours::numeric,2) FROM h";
  const auto rewritten = Rewrite(commented);
  const auto at = rewritten.find("/* kept once */");
  REQUIRE((at != std::string::npos));
  REQUIRE((rewritten.find("/* kept once */", at + 1) == std::string::npos));
  auto result = fixture.Query(commented);
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "-76.58"));
}

}

TEST_CASE("integral SUM quotients stay decimal through CTE and FILTER projections",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  VerifyIntegratedSumQuotientCases(fixture);
  VerifyIntegratedSumQuotientCommentIsKeptOnce(fixture);
}

namespace {

void VerifyEmptyProjectionQuotientIsNull(NumericFixture& fixture) {
  auto empty = fixture.Query(
      "WITH h AS (SELECT SUM(v) FILTER (WHERE false)/0.0 AS hours "
      "FROM (VALUES (1::bigint)) t(v)) SELECT ROUND(hours::numeric,2) FROM h");
  REQUIRE((!empty->HasError()));
  REQUIRE((empty->Collection().GetValue(0, 0).IsNull()));
}

void VerifyNativeInputProjectionQuotient(NumericFixture& fixture) {
  for (const char* const type : {"DOUBLE", "DECIMAL(18,3)"}) {
    const std::string query =
        "WITH h AS (SELECT SUM(v)/3600.0 AS hours FROM "
        "(VALUES (CAST(275705.125 AS " +
        std::string(type) +
        "))) t(v)) "
        "SELECT ROUND(hours::numeric,2),typeof(hours) FROM h";
    auto native = fixture.connection.Query(query);
    auto observed = fixture.Query(query);
    REQUIRE((!native->HasError()));
    REQUIRE((!observed->HasError()));
    REQUIRE((observed->Collection().GetValue(0, 0) == native->Collection().GetValue(0, 0)));
    REQUIRE((observed->Collection().GetValue(1, 0).ToString() == "DOUBLE"));
  }
}

void VerifyOutOfRangeProjectionQuotientIsRefused(NumericFixture& fixture) {
  auto too_large = fixture.Query(
      "WITH h AS (SELECT SUM(v)/3600.0 AS hours FROM "
      "(VALUES (1000000000000000000::bigint)) t(v)) SELECT ROUND(hours::numeric,2) FROM h");
  REQUIRE((too_large->HasError()));
  for (const char* const divisor : {"1000000000000.0", "1.000000000000000000000"}) {
    auto unsupported_scale = fixture.Query(
        "WITH h AS (SELECT SUM(v)/" + std::string(divisor) +
        " AS hours FROM (VALUES (1::bigint)) t(v)) SELECT ROUND(hours::numeric,2) FROM h");
    REQUIRE((unsupported_scale->HasError()));
    REQUIRE((unsupported_scale->GetError().find("verified 18-digit/20-scale range") !=
             std::string::npos));
  }
  auto zero = fixture.Query(
      "WITH h AS (SELECT SUM(v)/0.0 AS hours FROM "
      "(VALUES (1::bigint)) t(v)) SELECT ROUND(hours::numeric,2) FROM h");
  REQUIRE((zero->HasError()));
}

void VerifyUnsupportedProjectionQuotientsKeepTheirInput() {
  for (const char* const query :
       {"WITH h AS (SELECT SUM($1)/3600.0 AS hours FROM samples) SELECT "
        "ROUND(hours::numeric,2) FROM h",
        "WITH h AS (SELECT SUM(random())/3600.0 AS hours FROM samples) SELECT "
        "ROUND(hours::numeric,2) FROM h"}) {
    REQUIRE((Rewrite(query).find("__hyleon_sum_numeric_quotient") == std::string::npos));
  }
}

}

TEST_CASE("projection quotient preserves null priority native floating inputs and bounds",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  VerifyEmptyProjectionQuotientIsNull(fixture);
  VerifyNativeInputProjectionQuotient(fixture);
  VerifyOutOfRangeProjectionQuotientIsRefused(fixture);
  VerifyUnsupportedProjectionQuotientsKeepTheirInput();
}

namespace {

void VerifyRoundedIntegralHourCase(NumericFixture& fixture,
                                   const std::pair<std::string, std::string>& item) {
  const std::string query =
      "WITH b AS (SELECT v::numeric amount,d FROM "
      "(VALUES (" +
      item.first +
      "::bigint,1)) t(v,d)) SELECT "
      "ROUND((COALESCE(SUM(amount),0)/3600.00000000/NULLIF(COUNT(DISTINCT d),0))::numeric,2) "
      "FROM b";
  auto result = fixture.Query(query);
  INFO(query);
  INFO((result->HasError() ? result->GetError() : Rewrite(query)));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.second));
}

void VerifyRoundedIntegralHourCases(NumericFixture& fixture) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"275705", "76.58"},
      {"89", "0.02"},
      {"-18", "-0.01"},
      {"18", "0.01"},
      {"999999999999", "277777777.78"},
      {"-999999999999", "-277777777.78"}};
  for (const auto& item : cases) {
    VerifyRoundedIntegralHourCase(fixture, item);
  }
}

void VerifyRoundedIntegralHourWithoutDaysIsNull(NumericFixture& fixture) {
  const std::string no_days =
      "SELECT ROUND((SUM(v)/3600.0/NULLIF(COUNT(DISTINCT d),0))::numeric,2) "
      "FROM (VALUES (275705::bigint,NULL::INTEGER)) t(v,d)";
  auto empty = fixture.Query(no_days);
  REQUIRE((!empty->HasError()));
  REQUIRE((empty->Collection().GetValue(0, 0).IsNull()));
}

void VerifyRoundedIntegralHourMatchesNativeInput(NumericFixture& fixture) {
  for (const char* const type : {"DOUBLE", "DECIMAL(18,3)"}) {
    const std::string query =
        "SELECT ROUND((SUM(v)/3600.0/COUNT(DISTINCT d))::numeric,2) "
        "FROM (VALUES (CAST(275705.125 AS " +
        std::string(type) + "),1)) t(v,d)";
    auto native = fixture.connection.Query(query);
    auto observed = fixture.Query(query);
    REQUIRE((!native->HasError()));
    REQUIRE((!observed->HasError()));
    REQUIRE((observed->Collection().GetValue(0, 0) == native->Collection().GetValue(0, 0)));
  }
}

void VerifyRoundedIntegralHourUnsupportedFormsStayOpaque() {
  for (const char* const query :
       {"SELECT ROUND((SUM(v)/3600.0/MAX(d))::numeric,2) FROM samples",
        "SELECT ROUND((SUM(v)/3600.0/COUNT(d))::numeric(18,3),2) FROM samples",
        "SELECT ROUND((SUM(v)/3600.0/COUNT(d))::numeric,$1) FROM samples"}) {
    REQUIRE((Rewrite(query).find("lambda _qc") == std::string::npos));
  }
}

}

TEST_CASE("rounded integral hours per count keep the sequential PostgreSQL result",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  VerifyRoundedIntegralHourCases(fixture);
  VerifyRoundedIntegralHourWithoutDaysIsNull(fixture);
  VerifyRoundedIntegralHourMatchesNativeInput(fixture);
  VerifyRoundedIntegralHourUnsupportedFormsStayOpaque();
}

TEST_CASE("bounded chained rounding matches PostgreSQL scale and denominator boundaries",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  struct Oracle {
    const char* numerator;
    const char* divisor;
    int count;
    int scale;
    const char* expected;
  };
  const std::vector<Oracle> cases = {{"1", "999999999999999999.0", 1, 2, "0.00"},
                                     {"18", "3600.0", 2, 2, "0.00"},
                                     {"275705", "3600.00000000", 31, 0, "2"},
                                     {"275705", "3600.00000000", 31, 1, "2.5"},
                                     {"275705", "3600.00000000", 31, 2, "2.47"},
                                     {"999999999999", "3600.00000000", 31, 2, "8960573.48"},
                                     {"-999999999999", "3600.00000000", 31, 2, "-8960573.48"},
                                     {"-18", "-3600.0", 31, 2, "0.00"}};
  for (const auto& item : cases) {
    const std::string query =
        "SELECT ROUND((SUM(CASE WHEN i=0 THEN " + std::string(item.numerator) +
        "::bigint ELSE 0 END)/" + item.divisor + "/NULLIF(COUNT(DISTINCT i),0))::numeric," +
        std::to_string(item.scale) + ") FROM range(" + std::to_string(item.count) + ") t(i)";
    auto result = fixture.Query(query);
    INFO(query);
    INFO((result->HasError() ? result->GetError() : Rewrite(query)));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.expected));
  }
  for (const char* const numerator : {"1000000000000", "999999999999"}) {
    const std::string query = "SELECT ROUND((SUM(CASE WHEN i=0 THEN " + std::string(numerator) +
                              "::bigint ELSE 0 END)/999999999999999999.0/COUNT(i))::numeric,2) "
                              "FROM range(2) t(i)";
    auto native = fixture.connection.Query(query);
    auto observed = fixture.Query(query);
    REQUIRE((!native->HasError()));
    REQUIRE((!observed->HasError()));
    REQUIRE((observed->Collection().GetValue(0, 0) == native->Collection().GetValue(0, 0)));
  }
}

TEST_CASE("PG numeric SUM division keeps the original report values",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(id INTEGER, seconds BIGINT)");
  fixture.Execute(
      "INSERT INTO samples VALUES (0,275705),(1,275706),(2,275707),"
      "(3,-275705),(4,-275706),(5,-275707),(6,17),(7,18),(8,19),"
      "(9,-17),(10,-18),(11,-19),(12,0),(13,NULL)");
  const std::string sql =
      "SELECT id, ROUND((SUM(seconds) / 3600.0)::numeric, 2) AS hours "
      "FROM samples GROUP BY id ORDER BY id";
  const auto rewritten = Rewrite(sql);
  REQUIRE((rewritten.find("DECIMAL(31,0)") != std::string::npos));
  REQUIRE((rewritten.find("CAST(3600 AS DECIMAL(4,0)), 7") != std::string::npos));
  REQUIRE((rewritten.find("3600000000000000") != std::string::npos));
  auto result = fixture.Query(sql);
  INFO((result->HasError() ? result->GetError() : rewritten));
  REQUIRE((!result->HasError()));
  REQUIRE((result->RowCount() == 14));
  const std::vector<std::string> expected = {"76.58",  "76.59", "76.59", "-76.58", "-76.59",
                                             "-76.59", "0.00",  "0.01",  "0.01",   "0.00",
                                             "-0.01",  "-0.01", "0.00"};
  for (size_t i = 0; i < expected.size(); i++) {
    REQUIRE((result->Collection().GetValue(1, i).ToString() == expected[i]));
  }
  REQUIRE((result->Collection().GetValue(1, 13).IsNull()));
}

namespace {

void VerifyRoundingScaleCase(NumericFixture& fixture, std::size_t scale, bool negative,
                             const std::vector<std::string>& inputs,
                             const std::vector<std::string>& positives,
                             const std::vector<std::string>& negatives) {
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES (" + std::string(negative ? "-" : "") +
                  inputs[scale] + ")");
  auto result = fixture.Query("SELECT ROUND(CAST((SUM(seconds)/3600.0) AS decimal), " +
                              std::to_string(scale) + ") AS hours FROM samples");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() ==
           (negative ? negatives[scale] : positives[scale])));
}

void VerifyEmptyRoundedScaleIsNull(NumericFixture& fixture) {
  fixture.Execute("DELETE FROM samples");
  auto empty = fixture.Query("SELECT ROUND((SUM(seconds)/3600.0)::numeric,2) FROM samples");
  REQUIRE((!empty->HasError()));
  REQUIRE((empty->Collection().GetValue(0, 0).IsNull()));
}

}

TEST_CASE("PG numeric supported rounding scales keep signed ties away from zero",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(seconds BIGINT)");
  const std::vector<std::string> inputs = {"1800", "180", "18"};
  const std::vector<std::string> positives = {"1", "0.1", "0.01"};
  const std::vector<std::string> negatives = {"-1", "-0.1", "-0.01"};
  for (size_t scale = 0; scale < inputs.size(); scale++) {
    for (const bool negative : {false, true}) {
      VerifyRoundingScaleCase(fixture, scale, negative, inputs, positives, negatives);
    }
  }
  VerifyEmptyRoundedScaleIsNull(fixture);
}

TEST_CASE("PG numeric rewrite respects aliases comments and a signed divisor",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(\"seconds\" BIGINT)");
  fixture.Execute("INSERT INTO samples VALUES (275705)");
  const std::string sql =
      "SELECT -ROUND(CAST((SUM(s.\"seconds\") /* unit conversion */ / (-3600.0)) AS numeric), "
      "-- display precision\n 2) AS hours FROM samples AS s";
  const auto rewritten = Rewrite(sql);
  REQUIRE((rewritten.find("/* unit conversion */") != std::string::npos));
  REQUIRE((rewritten.find("-- display precision") != std::string::npos));
  auto result = fixture.Query(sql);
  INFO((result->HasError() ? result->GetError() : rewritten));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "76.58"));
}

TEST_CASE("PG numeric rewrite does not alter explicit precision or opaque SQL",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  const std::vector<std::string> unchanged = {
      "SELECT ROUND((SUM(seconds)/3600.0)::numeric(18,3),2) FROM samples",
      "SELECT ROUND(CAST(SUM(seconds)/3600.0 AS decimal(38,6)),2) FROM samples",
      "SELECT 'ROUND((SUM(seconds)/3600.0)::numeric,2)' AS text",
      "SELECT $$ROUND((SUM(seconds)/3600.0)::numeric,2)$$ AS text",
      "SELECT $body$ROUND((SUM(seconds)/3600.0)::numeric,2)$body$ AS text",
      "SELECT 1 -- ROUND((SUM(seconds)/3600.0)::numeric,2)\n",
      "SELECT 1 /* ROUND((SUM(seconds)/3600.0)::numeric,2) */",
      "SELECT \"ROUND((SUM(seconds)/3600.0)::numeric,2)\" FROM samples",
      "SELECT ROUND((SUM(seconds)/3600.0)::numeric,2) FROM samples; SELECT 1",
      ("WITH c AS (SELECT 1) UPDATE samples SET seconds=0 RETURNING "
       "ROUND((SUM(seconds)/3600.0)::numeric,2)"),
      ("WITH c AS (SELECT 1) DELETE FROM samples RETURNING "
       "ROUND((SUM(seconds)/3600.0)::numeric,2)"),
      "SELECT value::numeric[] FROM samples",
      "CREATE TABLE samples(value NUMERIC)",
      "SELECT CAST(value AS numeric(18,3)) FROM samples"};
  for (const auto& sql : unchanged) {
    INFO(sql);
    REQUIRE((Rewrite(sql) == sql));
  }
}

TEST_CASE("PG unsupported quotient forms only receive the bare cast compatibility",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  for (const std::string sql :
       {"SELECT private.round((SUM(seconds)/3600.0)::numeric,2) FROM samples",
        "SELECT ROUND((SUM(seconds)/3600)::numeric,2) FROM samples",
        "SELECT ROUND((SUM(seconds)/0.0)::numeric,2) FROM samples",
        "SELECT ROUND((AVG(seconds)/3600.0)::numeric,2) FROM samples",
        "SELECT ROUND((SUM(DISTINCT seconds)/3600.0)::numeric,2) FROM samples",
        "SELECT ROUND((SUM(seconds)/3.6e3)::numeric,2) FROM samples",
        "SELECT ROUND((SUM(seconds)/3600.0)::numeric,$1) FROM samples",
        "SELECT ROUND((SUM(seconds)/3600.0)::numeric,-1) FROM samples",
        "SELECT ROUND((SUM(seconds)/3600.0)::numeric,3) FROM samples"}) {
    INFO(sql);
    const auto result = Rewrite(sql);
    REQUIRE((result.find("decimal_division") == std::string::npos));
    REQUIRE(
        (result.find("\"__hyleon_internal_helpers\".main.__hyleon_numeric") != std::string::npos));
  }
}

namespace {

void VerifyIntegerBareCastKeepsDecimalZeroScale(NumericFixture& fixture) {
  for (const std::string type : {"SMALLINT", "INTEGER", "BIGINT", "HUGEINT"}) {
    std::string query = "SELECT typeof(CAST(CAST(12 AS ";
    query.append(type).append(") AS numeric)), CAST(12 AS ").append(type).append(")::numeric");
    const auto result = fixture.Query(query);
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == "DECIMAL(38,0)"));
    REQUIRE((result->Collection().GetValue(1, 0).ToString() == "12"));
  }
}

void VerifyDeclaredDecimalBareCastKeepsScale(NumericFixture& fixture) {
  auto decimal = fixture.Query(
      "SELECT CAST(1.230 AS DECIMAL(18,3))::numeric, "
      "typeof(CAST(1.230 AS DECIMAL(18,3))::numeric), NULL::numeric");
  REQUIRE((!decimal->HasError()));
  REQUIRE((decimal->Collection().GetValue(0, 0).ToString() == "1.230"));
  REQUIRE((decimal->Collection().GetValue(1, 0).ToString() == "DECIMAL(18,3)"));
  REQUIRE((decimal->Collection().GetValue(2, 0).IsNull()));
}

void VerifyConditionalAndLiteralBareCasts(NumericFixture& fixture) {
  auto conditional = fixture.Query(
      "SELECT CASE WHEN true THEN CASE WHEN true THEN 12::bigint "
      "ELSE 34::bigint END ELSE 56::bigint END::numeric");
  INFO((conditional->HasError() ? conditional->GetError() : ""));
  REQUIRE((!conditional->HasError()));
  REQUIRE((conditional->Collection().GetValue(0, 0).ToString() == "12"));
  auto typed = fixture.Query("SELECT BIGINT '12'::numeric");
  REQUIRE((!typed->HasError()));
  REQUIRE((typed->Collection().GetValue(0, 0).ToString() == "12"));
}

void VerifyHugeintBareCastBounds(NumericFixture& fixture) {
  auto maximum =
      fixture.Query("SELECT CAST('99999999999999999999999999999999999999' AS HUGEINT)::numeric");
  REQUIRE((!maximum->HasError()));
  auto overflow =
      fixture.Query("SELECT CAST('100000000000000000000000000000000000000' AS HUGEINT)::numeric");
  REQUIRE((overflow->HasError()));
}

}

TEST_CASE("PG bare numeric casts preserve integer and declared decimal scale",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  VerifyIntegerBareCastKeepsDecimalZeroScale(fixture);
  VerifyDeclaredDecimalBareCastKeepsScale(fixture);
  VerifyConditionalAndLiteralBareCasts(fixture);
  VerifyHugeintBareCastBounds(fixture);
}

TEST_CASE("PG bare numeric float and text keep their existing fallback conversion",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  for (const std::string sql :
       {"SELECT CAST(1.23456 AS DOUBLE)::numeric", "SELECT CAST('1.23456' AS numeric)",
        "SELECT CAST('bad' AS numeric)"}) {
    auto native = fixture.connection.Query(sql);
    auto translated = fixture.Query(sql);
    REQUIRE((native->HasError() == translated->HasError()));
    if (!native->HasError()) {
      REQUIRE((native->Collection().GetValue(0, 0).ToString() ==
               translated->Collection().GetValue(0, 0).ToString()));
    }
  }
}

TEST_CASE("PG bare numeric casts keep complete prepared parameter tokens",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  const auto result =
      Rewrite("SELECT $1::int AS i, $2::text AS t, $3::numeric AS n, $4::boolean AS b");
  REQUIRE((result.find("\"__hyleon_internal_helpers\".main.__hyleon_numeric($3)") !=
           std::string::npos));
  REQUIRE((result.find("$(pg_catalog") == std::string::npos));
  const auto division = Rewrite("SELECT $1::numeric / 3600.0 AS hours");
  INFO(division);
  REQUIRE((division.find("\"__hyleon_internal_helpers\".main.__hyleon_numeric($1)") !=
           std::string::npos));
  REQUIRE((division.find("decimal_division") == std::string::npos));
}

TEST_CASE("PG unrounded quotient respects the original expression boundary",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  auto addition = fixture.Query("SELECT 10 + 12::numeric / 3600.0");
  INFO((addition->HasError() ? addition->GetError() : ""));
  REQUIRE((!addition->HasError()));
  REQUIRE((addition->Collection().GetValue(0, 0).ToString() == "10.00333333333333333333"));
  auto parenthesized = fixture.Query("SELECT 10 * (12::numeric / 3600.0)");
  REQUIRE((!parenthesized->HasError()));
  REQUIRE((parenthesized->Collection().GetValue(0, 0).ToString() == "0.03333333333333333330"));
  auto signs = fixture.Query("SELECT 10 - -12::numeric / 3600.0, -12::numeric / 3600.0");
  REQUIRE((!signs->HasError()));
  REQUIRE((signs->Collection().GetValue(0, 0).ToString() == "10.00333333333333333333"));
  REQUIRE((signs->Collection().GetValue(1, 0).ToString() == "-0.00333333333333333333"));
  for (const std::string sql :
       {"SELECT 10 * 12::numeric / 3600.0", "SELECT 10 / 12::numeric / 3600.0",
        "SELECT 10 / -12::numeric / 3600.0", "SELECT 10 * +12::numeric / 3600.0",
        "SELECT 10 / - +12::numeric / 3600.0", "SELECT 10 * - -12::numeric / 3600.0"}) {
    REQUIRE((Rewrite(sql).find("decimal_division") == std::string::npos));
  }
}

TEST_CASE("PG numeric aggregate aliases filters and rates avoid intermediate double rounding",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"SELECT ROUND((COALESCE(SUM(v),0)/3600.0)::numeric,2) FROM (VALUES(17::bigint)) t(v)",
       "0.00"},
      {"WITH g AS (SELECT SUM(v) total FROM (VALUES(4301::bigint)) t(v)) SELECT "
       "ROUND((total/3600.0)::numeric,2) FROM g",
       "1.19"},
      {"WITH g AS (SELECT 198949::bigint a,200000::bigint b) SELECT "
       "ROUND((100.0*a/NULLIF(b,0))::numeric,2) FROM g",
       "99.47"},
      {"WITH b AS (SELECT v::numeric AS v FROM (VALUES(17::bigint)) t(v)) SELECT "
       "ROUND((COALESCE(SUM(v) FILTER (WHERE v>0),0)/3600.0)::numeric,2) FROM b",
       "0.00"},
      {"SELECT COALESCE(SUM(v),0)::numeric/3600.0 FROM (VALUES(12::bigint)) t(v)",
       "0.00333333333333333333"},
      {"SELECT ROUND((SUM(v+1)/3600.0)::numeric,2) FROM (VALUES(17::bigint)) t(v)", "0.01"},
      {"SELECT ROUND((COALESCE(SUM(v) FILTER(WHERE v<0),0)/3600.0)::numeric,2) FROM "
       "(VALUES(17::bigint)) t(v)",
       "0.00"},
      {"SELECT ROUND((COALESCE(SUM(v),0)/3600.0)::numeric,2) FROM (SELECT 17::bigint v WHERE "
       "false) t",
       "0.00"},
      {"WITH b AS (SELECT COALESCE(v,0)::numeric AS amount FROM (VALUES(17::bigint)) t(v)) SELECT "
       "ROUND((SUM(amount) FILTER(WHERE amount>0)/3600.0)::numeric,2) FROM b",
       "0.00"},
      {"WITH b AS (SELECT v::numeric amount FROM (VALUES(17::bigint)) t(v)) SELECT "
       "ROUND((SUM(amount)/3600.0)::numeric,2) FROM (SELECT amount FROM b UNION ALL SELECT amount "
       "FROM b WHERE false) s",
       "0.00"},
  };
  for (const auto& item : cases) {
    auto result = fixture.Query(item.first);
    INFO(item.first);
    INFO((result->HasError() ? result->GetError() : Rewrite(item.first)));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.second));
  }
  auto null = fixture.Query(
      "SELECT ROUND((100.0*a/NULLIF(b,0))::numeric,2) FROM (VALUES(12::bigint,0::bigint)) t(a,b)");
  REQUIRE((!null->HasError()));
  REQUIRE((null->Collection().GetValue(0, 0).IsNull()));
}

TEST_CASE("PG exact quotient preserves unrelated casts and other uses of the same CTE alias",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  auto result = fixture.Query(
      "WITH b AS (SELECT v::numeric amount FROM (VALUES(17::bigint)) t(v)) "
      "SELECT amount,typeof(amount),ROUND((amount/3600.0)::numeric,2),"
      "CAST('1.23456' AS numeric) FROM b");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "17"));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "DECIMAL(38,0)"));
  REQUIRE((result->Collection().GetValue(2, 0).ToString() == "0.00"));
  REQUIRE((result->Collection().GetValue(3, 0).ToString() == "1.235"));
}

TEST_CASE("PG expression quotient has explicit decimal scale and precision bounds",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"SELECT v::numeric/10000.0 FROM (VALUES(10001::bigint)) t(v)", "1.00010000000000000000"},
      {"SELECT v::numeric/10000.0 FROM (VALUES(99999999::bigint)) t(v)",
       "9999.99990000000000000000"},
      {"SELECT ROUND((COALESCE(SUM(v),0)/3600.0)::numeric,2) FROM (VALUES(-18::bigint)) t(v)",
       "-0.01"},
      {"SELECT v::numeric/3600.0 FROM (VALUES(CAST(12 AS DECIMAL(18,3)))) t(v)",
       "0.00333333333333333333"},
  };
  for (const auto& item : cases) {
    auto result = fixture.Query(item.first);
    INFO(item.first);
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.second));
  }
  for (const std::string sql :
       {"SELECT ROUND((COALESCE(SUM(v),0)/3600.0)::numeric,2) FROM (VALUES(17.25::DECIMAL(18,2))) "
        "t(v)",
        "SELECT ROUND((COALESCE(SUM(v),0)/3600.0)::numeric,2) FROM (VALUES(17.0::DOUBLE)) t(v)",
        "SELECT v::numeric/3600.0 FROM (VALUES(1000000000000000000::HUGEINT)) t(v)",
        "SELECT v::numeric/3600.0 FROM (VALUES(CAST(12 AS DECIMAL(30,25)))) t(v)"}) {
    auto result = fixture.Query(sql);
    INFO(sql);
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("PG numeric quotient") != std::string::npos));
  }
  std::string nested = "value";
  for (int i = 0; i < 40; i++) {
    nested.insert(0, "CAST(");
    nested.append(" AS numeric)");
  }
  const std::string update = "WITH c AS (SELECT 1) UPDATE samples SET value=" + nested;
  REQUIRE((Rewrite(update) == update));
}

TEST_CASE("PG numeric permits a SELECT CTE trailing semicolon and multiple outputs",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  auto result = fixture.Query(
      "WITH samples AS (SELECT CAST(275705 AS BIGINT) AS seconds) "
      "SELECT ROUND((SUM(seconds)/3600.0)::numeric,2) AS hours, "
      "ROUND(CAST(SUM(seconds)/(-3600.0) AS decimal),2) AS negative FROM samples;");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "76.58"));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == "-76.58"));
}

TEST_CASE("PG numeric supports the signed integer column families",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  for (const std::string type : {"SMALLINT", "INTEGER", "BIGINT"}) {
    fixture.Execute("CREATE OR REPLACE TABLE samples(value " + type + ")");
    fixture.Execute("INSERT INTO samples VALUES (18)");
    auto result = fixture.Query("SELECT ROUND((SUM(value)/3600.0)::numeric,2) FROM samples");
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == "0.01"));
  }
}

TEST_CASE("PG numeric refuses floating-point and boolean SUM inputs",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  for (const std::string type : {"DOUBLE", "BOOLEAN"}) {
    fixture.Execute("CREATE OR REPLACE TABLE samples(value " + type + ")");
    fixture.Execute(type == "BOOLEAN" ? "INSERT INTO samples VALUES (true)"
                                      : "INSERT INTO samples VALUES (275705.25)");
    auto result = fixture.Query("SELECT ROUND((SUM(value)/3600.0)::numeric,2) FROM samples");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("signed integer SUM input") != std::string::npos));
  }
}

TEST_CASE("PG numeric accepts checked integral and fractional DECIMAL aliases",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(value DECIMAL(31,10))");
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"275705", "76.58"}, {"275705.25", "76.58"},   {"17.999999999", "0.00"},
      {"18", "0.01"},      {"18.000000001", "0.01"}, {"-18.000000001", "-0.01"}};
  const std::string query = "SELECT ROUND((SUM(value)/3600.0)::numeric,2) FROM samples";
  for (const auto& item : cases) {
    fixture.Execute("DELETE FROM samples");
    fixture.Execute("INSERT INTO samples VALUES(" + item.first + ")");
    auto result = fixture.Query(query);
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.second));
  }
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES(0.0000000001)");
  REQUIRE((fixture.Query(query)->HasError()));
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES(NULL)");
  auto null = fixture.Query(query);
  REQUIRE((!null->HasError()));
  REQUIRE((null->Collection().GetValue(0, 0).IsNull()));
}

namespace {

std::string IntegralTextDifferenceQuery() {
  return "WITH units AS (SELECT GREATEST((stop::numeric-start::numeric)/1000000000.0,0) AS seconds "
         "FROM samples) SELECT ROUND((SUM(seconds)/3600.0)::numeric,2) FROM units";
}

void VerifyTextDifferenceCase(NumericFixture& fixture,
                              const std::pair<std::string, std::string>& item) {
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES('" + item.first + "','1794774627000000000')");
  const std::string query = IntegralTextDifferenceQuery();
  auto result = fixture.Query(query);
  INFO((result->HasError() ? result->GetError() : Rewrite(query)));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == item.second));
}

void VerifyTextDifferenceCases(NumericFixture& fixture) {
  const std::vector<std::pair<std::string, std::string>> cases = {{"1794774645000000000", "0.01"},
                                                                  {"1794774644999999999", "0.00"},
                                                                  {"1794774645000000001", "0.01"},
                                                                  {"1794774627000000001", "0.00"},
                                                                  {"1794774626999999999", "0.00"}};
  for (const auto& item : cases) {
    VerifyTextDifferenceCase(fixture, item);
  }
}

void VerifyTextDifferenceNullRowsAreZero(NumericFixture& fixture) {
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES(NULL,'0'),('0',NULL)");
  auto null = fixture.Query(IntegralTextDifferenceQuery());
  REQUIRE((!null->HasError()));
  REQUIRE((null->Collection().GetValue(0, 0).ToString() == "0.00"));
}

void VerifyTextDifferenceAggregateRoundsUp(NumericFixture& fixture) {
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES('8999999999','0'),('9000000001','0'),(NULL,'0')");
  auto aggregate = fixture.Query(IntegralTextDifferenceQuery());
  INFO((aggregate->HasError() ? aggregate->GetError() : ""));
  REQUIRE((!aggregate->HasError()));
  REQUIRE((aggregate->Collection().GetValue(0, 0).ToString() == "0.01"));
  fixture.Execute("INSERT INTO samples VALUES('invalid','0')");
  REQUIRE((fixture.Query(IntegralTextDifferenceQuery())->HasError()));
}

void VerifyTextDifferenceInvalidInputsAreRefused(NumericFixture& fixture) {
  for (const std::string& bad :
       std::vector<std::string>{"1.5", "1e18", "bad", std::string(39, '9')}) {
    fixture.Execute("DELETE FROM samples");
    fixture.Execute("INSERT INTO samples VALUES('" + bad + "','0')");
    REQUIRE((fixture.Query(IntegralTextDifferenceQuery())->HasError()));
  }
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES('" + std::string(38, '9') + "','-" +
                  std::string(38, '9') + "')");
  REQUIRE((fixture.Query(IntegralTextDifferenceQuery())->HasError()));
  REQUIRE((fixture.Query("SELECT '1794774645000000000'::numeric")->HasError()));
}

}

TEST_CASE("integral text differences keep their units before a CTE aggregate",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(stop VARCHAR,start VARCHAR)");
  VerifyTextDifferenceCases(fixture);
  VerifyTextDifferenceNullRowsAreZero(fixture);
  VerifyTextDifferenceAggregateRoundsUp(fixture);
  VerifyTextDifferenceInvalidInputsAreRefused(fixture);
}

TEST_CASE("checked decimal aggregates do not evaluate an unused overflowing decimal SUM",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(value DECIMAL(38,18))");
  fixture.Execute("INSERT INTO samples SELECT 9000000000000000000 FROM range(20)");
  fixture.Execute("INSERT INTO samples SELECT -9000000000000000000 FROM range(20)");
  auto result = fixture.Query("SELECT ROUND((SUM(value)/3600.0)::numeric,2) FROM samples");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "0.00"));
}

TEST_CASE("PG numeric checks the finite PostgreSQL division range",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(value BIGINT)");
  fixture.Execute("INSERT INTO samples VALUES (3599999999999999)");
  const std::string sql = "SELECT ROUND((SUM(value)/3600.0)::numeric,2) FROM samples";
  auto accepted = fixture.Query(sql);
  INFO((accepted->HasError() ? accepted->GetError() : ""));
  REQUIRE((!accepted->HasError()));
  REQUIRE((accepted->Collection().GetValue(0, 0).ToString() == "1000000000000.00"));
  for (const std::string value :
       {"3600000000000000", "-3600000000000000", "9223372036854775807", "-9223372036854775808"}) {
    fixture.Execute("DELETE FROM samples");
    fixture.Execute("INSERT INTO samples VALUES (" + value + ")");
    auto rejected = fixture.Query(sql);
    REQUIRE((rejected->HasError()));
    REQUIRE((rejected->GetError().find("verified precision range") != std::string::npos));
  }
  fixture.Execute("DELETE FROM samples");
  fixture.Execute("INSERT INTO samples VALUES (9223372036854775807)");
  auto padded =
      fixture.Query("SELECT ROUND((SUM(value)/3600.0000000000000)::numeric,2) FROM samples");
  REQUIRE((!padded->HasError()));
  REQUIRE((padded->Collection().GetValue(0, 0).ToString() == "2562047788015215.50"));
}

TEST_CASE("PG numeric bound arithmetic handles negative powers and an empty nonzero range",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  NumericFixture fixture;
  fixture.Execute("CREATE TABLE samples(value BIGINT)");
  fixture.Execute("INSERT INTO samples VALUES (123456789012345)");
  const std::string negative_power =
      "SELECT ROUND((SUM(value)/1234567890123456789.0)::numeric,2) FROM samples";
  REQUIRE((Rewrite(negative_power).find("123456789012346") != std::string::npos));
  auto inside = fixture.Query(negative_power);
  REQUIRE((!inside->HasError()));
  REQUIRE((inside->Collection().GetValue(0, 0).ToString() == "0.00"));
  fixture.Execute("UPDATE samples SET value=123456789012346");
  REQUIRE((fixture.Query(negative_power)->HasError()));
  fixture.Execute("UPDATE samples SET value=0");
  const std::string zero_only =
      "SELECT ROUND((SUM(value)/0.0012345678901234)::numeric,2) FROM samples";
  auto zero = fixture.Query(zero_only);
  REQUIRE((!zero->HasError()));
  REQUIRE((zero->Collection().GetValue(0, 0).ToString() == "0.00"));
  fixture.Execute("UPDATE samples SET value=1");
  REQUIRE((fixture.Query(zero_only)->HasError()));
}

TEST_CASE("integral numeric difference division keeps the pinned rewrite text",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  const std::string rewritten = Rewrite("SELECT (a::numeric - b::numeric) / 100.0 FROM t");
  REQUIRE((rewritten.find("__hyleon_integral_numeric") != std::string::npos));
  REQUIRE((rewritten == "SELECT decimal_division(CAST((\"__hyleon_internal_helpers\".main."
                        "__hyleon_integral_numeric((a)) - \"__hyleon_internal_helpers\".main."
                        "__hyleon_integral_numeric((b))) AS DECIMAL(36,0)), CAST(100 AS "
                        "DECIMAL(3,0)), 2) FROM t"));
}

TEST_CASE("integral numeric difference division returns tokens on its own text",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  const std::string query = "SELECT (a::numeric - b::numeric) / 100.0 FROM t";
  const auto initial = TokenizeSql(query, SqlBrackets::ParenthesesAndSquares);
  const SqlText rewritten = RewriteRoundedNumericDivision(query, initial);
  REQUIRE_FALSE(rewritten.empty());
  REQUIRE(!rewritten.tokens().items.empty());
  const std::string_view text = rewritten.sql();
  for (const auto& item : rewritten.tokens().items) {
    INFO(item.text);
    REQUIRE((item.text == text.substr(item.begin, item.end - item.begin)));
  }
}

namespace {

using ::hyleon::pgwire::IntegerQuotientScaleStep;
using ::hyleon::pgwire::kIntegerWeightBands;

void VerifyIntegerWeightBands() {
  REQUIRE((kIntegerWeightBands.size() == 4));
  const std::vector<std::pair<int, int64_t>> expected = {
      {4, 10000000000000000LL}, {3, 1000000000000LL}, {2, 100000000LL}, {1, 10000LL}};
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE((kIntegerWeightBands.at(index).weight == expected[index].first));
    REQUIRE((kIntegerWeightBands.at(index).power == expected[index].second));
  }
}

void VerifyIntegerQuotientSteps(const std::vector<IntegerQuotientScaleStep>& steps,
                                const std::vector<IntegerQuotientScaleStep>& expected) {
  REQUIRE((steps.size() == expected.size()));
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE((steps[index].weight == expected[index].weight));
    REQUIRE((steps[index].scale == expected[index].scale));
  }
}

}

TEST_CASE("integer quotient weights and scales come from the shared ladder",
          "[pgwire_catalog_compat][pgwire_catalog_compat_numeric][numeric]") {
  VerifyIntegerWeightBands();
  VerifyIntegerQuotientSteps(IntegerQuotientScaleSteps(0, 20),
                             {{-1, 20}, {0, 16}, {1, 12}, {2, 8}, {3, 4}, {4, 0}});
  VerifyIntegerQuotientSteps(
      IntegerQuotientScaleSteps(0, 36),
      {{-5, 36}, {-4, 32}, {-3, 28}, {-2, 24}, {-1, 20}, {0, 16}, {1, 12}, {2, 8}, {3, 4}, {4, 0}});
  VerifyIntegerQuotientSteps(IntegerQuotientScaleSteps(8, 20),
                             {{-1, 20}, {0, 16}, {1, 12}, {2, 8}});
}
