#include "hyleon/testing/plan_fixture.hpp"

#include "hyleon/testing/plan_assertions.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using namespace hyleon::sql;
using namespace ::hyleon::testing;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__)
#define HYLEON_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define HYLEON_TEST_SANITIZED 1
#endif
#endif

namespace {

void RequireTypePredicateCounts(const auto& count_where) {
  REQUIRE((count_where("ts_us >= TIMESTAMP '2020-01-02 00:00:00'") == 2));
  REQUIRE((count_where("ts_ns >= CAST(TIMESTAMP '2020-01-02 00:00:00' AS TIMESTAMP_NS)") == 2));
  REQUIRE((count_where("d_small > CAST('10.00' AS DECIMAL(9,2))") == 1));
  REQUIRE((count_where(
               "d_big = CAST('1234567890123456789012345678.1234567890' AS DECIMAL(38,10))") == 1));
  REQUIRE((count_where("s.a = 2") == 1));
  REQUIRE((count_where("s.a IS NULL") == 1));
}

void RequireTypePredicatePushdown(duckdb::Connection& db, const auto& aggregate,
                                  const std::string& dataset) {
  RequirePositiveField(db, aggregate("ts_us >= TIMESTAMP '2020-01-02 00:00:00'"),
                       "Lance Exec IR Bytes");
  RequirePositiveField(db, aggregate("d_small > CAST('10.00' AS DECIMAL(9,2))"),
                       "Lance Exec IR Bytes");
  RequirePositiveField(db, aggregate("s.a = 2"), "Lance Exec IR Bytes");

  RequirePositiveField(
      db, ExplainPlan(db, PlanKind::Physical, "SELECT s.a FROM " + dataset + " WHERE s.a = 2"),
      "Lance Filter IR Bytes (Bind)");

  RequireField(db, aggregate("ts_us < 'infinity'::TIMESTAMP"), "Lance Filter IR Bytes", "0");
}

void RequireDistinctFromCounts(const auto& count_where) {
  REQUIRE((count_where("a IS NOT DISTINCT FROM b") == 4));
  REQUIRE((count_where("a IS DISTINCT FROM b") == 3));
  REQUIRE((count_where("f1 IS NOT DISTINCT FROM f2") == 4));
  REQUIRE((count_where("f1 IS DISTINCT FROM f2") == 3));
  REQUIRE((count_where("f1 IS NOT DISTINCT FROM NULL") == 1));
  REQUIRE((count_where("f1 IS DISTINCT FROM NULL") == 6));
}

void RequireDistinctFromPushdown(duckdb::Connection& db, const std::string& dataset,
                                 const auto& count_where, const auto& scan) {
  RequirePositiveField(db, scan("a", "a IS NOT DISTINCT FROM b"), "Lance Filter IR Bytes");
  RequirePositiveField(db, scan("a", "a IS DISTINCT FROM b"), "Lance Filter IR Bytes");
  RequirePositiveField(db, scan("f1", "f1 IS NOT DISTINCT FROM f2"), "Lance Filter IR Bytes");

  REQUIRE((count_where("f1 IS NOT DISTINCT FROM 'nan'::DOUBLE") == 2));
  REQUIRE((count_where("f1 IS DISTINCT FROM 'nan'::DOUBLE") == 5));
  REQUIRE((count_where("f1 = 'nan'::DOUBLE") == 2));
  REQUIRE((count_where("f1 <> 'nan'::DOUBLE") == 4));
  REQUIRE((count_where("f1 = 'inf'::DOUBLE") == 1));
  REQUIRE((count_where("f1 = '-inf'::DOUBLE") == 1));

  for (const auto& predicate : {"f1 IS NOT DISTINCT FROM 'nan'::DOUBLE", "f1 = 'inf'::DOUBLE"}) {
    const auto plan = ExplainPlan(db, PlanKind::Analyzed,
                                  "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
    RequirePositiveField(db, plan, "Lance Exec IR Bytes");
    RequireFieldPresent(db, plan, "Lance Rows Scanned");
  }
}

TEST_CASE("timestamp, decimal and struct predicates are encoded into the filter IR",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_filter_ir_types");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("filter_ir_types.lance");

  Execute(db,
          R"(COPY (
  SELECT
    1::BIGINT AS id,
    TIMESTAMP '2020-01-01 00:00:00' AS ts_us,
    CAST(TIMESTAMP '2020-01-01 00:00:00' AS TIMESTAMP_NS) AS ts_ns,
    CAST('9.99' AS DECIMAL(9,2)) AS d_small,
    CAST('0.0000000000' AS DECIMAL(38,10)) AS d_big,
    struct_pack(a := 1::INTEGER, b := 'x'::VARCHAR) AS s
  UNION ALL
  SELECT
    2::BIGINT AS id,
    TIMESTAMP '2020-01-03 00:00:00' AS ts_us,
    CAST(TIMESTAMP '2020-01-03 00:00:00' AS TIMESTAMP_NS) AS ts_ns,
    CAST('10.00' AS DECIMAL(9,2)) AS d_small,
    CAST('1234567890123456789012345678.1234567890' AS DECIMAL(38,10)) AS d_big,
    struct_pack(a := 2::INTEGER, b := 'y'::VARCHAR) AS s
  UNION ALL
  SELECT
    3::BIGINT AS id,
    TIMESTAMP '2020-01-05 00:00:00' AS ts_us,
    CAST(TIMESTAMP '2020-01-05 00:00:00' AS TIMESTAMP_NS) AS ts_ns,
    CAST('10.01' AS DECIMAL(9,2)) AS d_small,
    CAST('-1.0000000000' AS DECIMAL(38,10)) AS d_big,
    NULL::STRUCT(a INTEGER, b VARCHAR) AS s
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const auto count_where = [&](const std::string& predicate) {
    return ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };
  const auto aggregate = [&](const std::string& predicate) {
    return ExplainPlan(db, PlanKind::Analyzed,
                       "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };

  RequireTypePredicateCounts(count_where);
  RequireTypePredicatePushdown(db, aggregate, dataset);
}

TEST_CASE("IS DISTINCT FROM and IS NOT DISTINCT FROM are encoded into the filter IR",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_is_distinct_from");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("distinct_from_pushdown.lance");

  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, NULL::INTEGER AS a, NULL::INTEGER AS b, 'nan'::DOUBLE AS f1, 'nan'::DOUBLE AS f2
  UNION ALL SELECT 2::BIGINT AS id, NULL::INTEGER AS a, 1::INTEGER AS b, 'nan'::DOUBLE AS f1, 1.0::DOUBLE AS f2
  UNION ALL SELECT 3::BIGINT AS id, 1::INTEGER AS a, NULL::INTEGER AS b, NULL::DOUBLE AS f1, NULL::DOUBLE AS f2
  UNION ALL SELECT 4::BIGINT AS id, 1::INTEGER AS a, 1::INTEGER AS b, 1.0::DOUBLE AS f1, 1.0::DOUBLE AS f2
  UNION ALL SELECT 5::BIGINT AS id, 1::INTEGER AS a, 2::INTEGER AS b, 2.0::DOUBLE AS f1, 3.0::DOUBLE AS f2
  UNION ALL SELECT 6::BIGINT AS id, 1::INTEGER AS a, 1::INTEGER AS b, 'inf'::DOUBLE AS f1, 'inf'::DOUBLE AS f2
  UNION ALL SELECT 7::BIGINT AS id, 1::INTEGER AS a, 1::INTEGER AS b, '-inf'::DOUBLE AS f1, 'inf'::DOUBLE AS f2
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const auto count_where = [&](const std::string& predicate) {
    return ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };
  const auto scan = [&](const std::string& projection, const std::string& predicate) {
    return ExplainPlan(
        db, PlanKind::Analyzed,
        "SELECT " + projection + " FROM " + dataset + " WHERE " + predicate + " LIMIT 1");
  };

  RequireDistinctFromCounts(count_where);
  RequireDistinctFromPushdown(db, dataset, count_where, scan);
}

TEST_CASE("LIKE and ILIKE filters are pushed into the scan", "[explain_assertions]") {
  PlanFixture fixture("pushdown_like");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("like_pushdown.lance");

  Execute(db,
          R"(COPY (
  SELECT * FROM (VALUES
    ('Alice'), ('ALICE'), ('a_c'), ('a%c'), ('aXc'), ('prefix_suffix'), ('prefixxx'), ('xxsuffix')
  ) t(s)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const auto count_where = [&](const std::string& predicate) {
    return ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };

  REQUIRE((count_where("s LIKE 'Al%'") == 1));
  REQUIRE((count_where("s ILIKE 'al%'") == 2));
  REQUIRE((count_where("s LIKE 'pre%'") == 2));
  REQUIRE((count_where("s LIKE '%suffix'") == 2));
  REQUIRE((count_where(R"(s LIKE E'a\\%c' ESCAPE E'\\')") == 1));
  REQUIRE((count_where(R"(s LIKE E'a\\_c' ESCAPE E'\\')") == 1));

  const auto like_plan = ExplainPlan(db, PlanKind::Physical,
                                     "SELECT s FROM " + dataset + " WHERE s LIKE 'a%c' LIMIT 1");
  RequirePositiveField(db, like_plan, "Lance Filter IR Bytes (Bind)");
  RequireFieldFragment(db, like_plan, "Lance Plan (Bind)", "full_filter=s LIKE");
  RequireFieldFragment(db, like_plan, "Lance Plan (Bind)", "a%c");

  const auto ilike_plan = ExplainPlan(db, PlanKind::Physical,
                                      "SELECT s FROM " + dataset + " WHERE s ILIKE 'a%c' LIMIT 1");
  RequirePositiveField(db, ilike_plan, "Lance Filter IR Bytes (Bind)");
  RequireFieldFragment(db, ilike_plan, "Lance Plan (Bind)", "full_filter=s ILIKE");
  RequireFieldFragment(db, ilike_plan, "Lance Plan (Bind)", "a%c");

  RequireField(db,
               ExplainPlan(db, PlanKind::Analyzed,
                           "SELECT s FROM " + dataset + " WHERE s LIKE 'a%c' LIMIT 1"),
               "Lance Filter Pushdown Fallbacks", "0");
}

TEST_CASE("an unencodable filter degrades LIMIT and OFFSET instead of failing",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_limit_filter_fallback");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("limit_filter_fallback.lance");
  const auto pushable = fixture.Quoted("limit_filter_pushable.lance");
  const auto selective = fixture.Quoted("limit_filter_selective.lance");

  Execute(db,
          R"(COPY (
  SELECT id::BIGINT AS id, TIMESTAMP '2020-01-01 00:00:00' + (id * INTERVAL '1 DAY') AS ts
  FROM generate_series(1, 10) t(id)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const std::string unpushable = "ts < 'infinity'::TIMESTAMP";

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + unpushable) == 10));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + dataset + " WHERE " +
                               unpushable + " LIMIT 3)") == 3));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + dataset + " WHERE " +
                               unpushable + " LIMIT 3 OFFSET 2)") == 3));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + dataset + " WHERE " +
                               unpushable + " LIMIT 100)") == 10));

  RequireRows(db, "SELECT id FROM " + dataset + " WHERE " + unpushable + " ORDER BY id LIMIT 2",
              {"1", "2"});
  RequireRows(
      db, "SELECT id FROM " + dataset + " WHERE " + unpushable + " ORDER BY id LIMIT 2 OFFSET 5",
      {"6", "7"});

  RequireField(db,
               ExplainPlan(db, PlanKind::Analyzed,
                           "SELECT * FROM " + dataset + " WHERE " + unpushable + " LIMIT 3"),
               "Lance Limit Offset Pushdown", "false");

  Execute(db,
          R"(COPY (
  SELECT id::BIGINT AS id FROM generate_series(1, 20) t(id)
) TO )" + pushable +
              PlanFixture::LanceWriteOptions("overwrite"));
  RequireField(
      db,
      ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + pushable + " WHERE id > 5 LIMIT 3"),
      "Lance Limit Offset Pushdown", "true");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + pushable +
                               " WHERE id > 5 LIMIT 3)") == 3));

  Execute(db,
          R"(COPY (
  SELECT id::BIGINT AS id, TIMESTAMP '2020-01-01 00:00:00' + (id * INTERVAL '1 DAY') AS ts
  FROM generate_series(1, 20) t(id)
) TO )" + selective +
              PlanFixture::LanceWriteOptions("overwrite"));
  const std::string selection = "id > 15 AND ts < 'infinity'::TIMESTAMP";
  RequireRows(db, "SELECT id FROM " + selective + " WHERE " + selection + " ORDER BY id LIMIT 3",
              {"16", "17", "18"});
  RequireRows(
      db, "SELECT id FROM " + selective + " WHERE " + selection + " ORDER BY id LIMIT 2 OFFSET 2",
      {"18", "19"});
  RequireRows(db, "SELECT id FROM " + selective + " WHERE " + selection + " ORDER BY id LIMIT 3",
              {"16", "17", "18"});
}

TEST_CASE("regexp_matches and SIMILAR TO filters are pushed into the scan",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_regex");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("regex_pushdown.lance");

  Execute(db,
          R"(COPY (
  SELECT * FROM (VALUES ('Alice'), ('ALICE'), ('a.c'), ('abc'), ('aXc'), ('zzz')) t(s)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const auto count_where = [&](const std::string& predicate) {
    return ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };

  REQUIRE((count_where("regexp_matches(s, 'a.c')") == 3));
  REQUIRE((count_where("regexp_matches(s, '^ali', 'i')") == 2));
  REQUIRE((count_where("s SIMILAR TO 'A.*'") == 2));

  RequirePositiveField(
      db,
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT s FROM " + dataset + " WHERE regexp_matches(s, '^ali', 'i')"),
      "Lance Filter IR Bytes (Bind)");

  REQUIRE((count_where("regexp_matches(s, 'a.c', 'p')") == 3));
  RequireField(
      db,
      ExplainPlan(db, PlanKind::Analyzed,
                  "SELECT count(*) FROM " + dataset + " WHERE regexp_matches(s, 'a.c', 'p')"),
      "Lance Pushed Filter Parts", "0");
}

TEST_CASE("regexp classes follow DuckDB ASCII semantics by staying in DuckDB",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_regexp_classes");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("regexp_classes.lance");
  Execute(db,
          R"(COPY (
  SELECT * FROM (VALUES ('123'), ('abc'), (chr(233) || 'abc'), ('abc' || chr(233)),
                        (chr(1642) || chr(1643)), (chr(178)), (chr(233)), ('a b'),
                        ('a' || chr(160) || 'b'), ('_')) t(s)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const auto query = [&](const std::string& pattern) {
    return "SELECT s FROM " + dataset + " WHERE regexp_matches(s, " + pattern + ") ORDER BY s";
  };
  RequireRows(db, query(R"('\d')"), {"123"});
  RequireRows(db, query(R"('\w')"),
              {"123", "_", "a b", "abc", "abc\xC3\xA9",
               "a\xC2\xA0"
               "b",
               "\xC3\xA9"
               "abc"});
  RequireRows(db, query(R"('\s')"), {"a b"});
  RequireRows(db, query(R"('\babc\b')"),
              {"abc", "abc\xC3\xA9",
               "\xC3\xA9"
               "abc"});
  RequireField(db,
               ExplainPlan(db, PlanKind::Physical,
                           "SELECT s FROM " + dataset + R"( WHERE regexp_matches(s, '\d'))"),
               "Lance Pushed Filter Parts", "0");
}

TEST_CASE("string predicates are pushed into the exec IR", "[explain_assertions]") {
  PlanFixture fixture("pushdown_string_functions");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("string_functions_pushdown.lance");

  Execute(db,
          R"(COPY (
  SELECT * FROM (VALUES
    ('Alice'), ('ALICE'), ('prefix_suffix'), ('xxsuffix'), ('middle'), (NULL)
  ) t(s)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const auto count_where = [&](const std::string& predicate) {
    return ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };

  REQUIRE((count_where("starts_with(s, 'Al')") == 1));
  REQUIRE((count_where("ends_with(s, 'suffix')") == 2));
  REQUIRE((count_where("contains(s, 'fix')") == 2));
  REQUIRE((count_where("lower(s) = 'alice'") == 2));
  REQUIRE((count_where("upper(s) = 'ALICE'") == 2));

  RequirePositiveField(
      db,
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT count(*) FROM " + dataset + " WHERE starts_with(s, 'Al')"),
      "Lance Exec IR Bytes");
  RequireFieldPresent(
      db,
      ExplainPlan(db, PlanKind::Analyzed,
                  "SELECT count(*) FROM " + dataset + " WHERE starts_with(s, 'Al')"),
      "Lance Rows Scanned");
}

TEST_CASE("heavy columns are deferred when the filter cannot be pushed", "[explain_assertions]") {
  PlanFixture fixture("scan_deferred_materialization");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("deferred_mat.lance");
  const auto multi = fixture.Quoted("deferred_multi.lance");

  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, 10::INTEGER AS category, 'aaa'::VARCHAR AS name, repeat('x', 2000)::BLOB AS blob_data
  UNION ALL SELECT 2, 20, 'bbb', repeat('y', 2000)::BLOB
  UNION ALL SELECT 3, 10, 'ccc', repeat('z', 2000)::BLOB
  UNION ALL SELECT 4, 30, 'ddd', repeat('w', 2000)::BLOB
  UNION ALL SELECT 5, 10, 'eee', repeat('x', 2000)::BLOB
  UNION ALL SELECT 6, 40, 'fff', repeat('y', 2000)::BLOB
  UNION ALL SELECT 7, 10, 'ggg', repeat('z', 2000)::BLOB
  UNION ALL SELECT 8, 50, 'hhh', repeat('w', 2000)::BLOB
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const std::string unpushable = "id::VARCHAR LIKE '%3%'";

  RequireField(
      db, ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + dataset + " WHERE category = 10"),
      "Lance Deferred Materialization", "false");

  const auto deferred_plan =
      ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + dataset + " WHERE " + unpushable);
  RequireField(db, deferred_plan, "Lance Deferred Materialization", "true");
  RequireField(db, deferred_plan, "Lance Deferred Columns", "blob_data");

  RequireRows(db,
              "SELECT id, octet_length(blob_data) FROM " + dataset + " WHERE " + unpushable +
                  " ORDER BY id",
              {"3|2000"});
  RequireRows(db,
              "SELECT id, octet_length(blob_data) FROM " + dataset + " WHERE category = 10" +
                  " ORDER BY id",
              {"1|2000", "3|2000", "5|2000", "7|2000"});

  Execute(db, "SET lance_deferred_materialization = false");
  RequireField(
      db, ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + dataset + " WHERE " + unpushable),
      "Lance Deferred Materialization", "false");
  RequireRows(db,
              "SELECT id, octet_length(blob_data) FROM " + dataset + " WHERE " + unpushable +
                  " ORDER BY id",
              {"3|2000"});

  Execute(db, "SET lance_deferred_materialization = true");
  RequireField(
      db, ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + dataset + " WHERE " + unpushable),
      "Lance Deferred Materialization", "true");

  RequireField(db, ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + dataset),
               "Lance Deferred Materialization", "false");
  RequireField(db,
               ExplainPlan(db, PlanKind::Analyzed,
                           "SELECT id, category FROM " + dataset + " WHERE " + unpushable),
               "Lance Deferred Materialization", "false");

  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, 10::INTEGER AS cat, repeat('a', 2000)::BLOB AS heavy
  UNION ALL SELECT 2, 20, repeat('b', 2000)::BLOB
  UNION ALL SELECT 3, 10, repeat('c', 2000)::BLOB
  UNION ALL SELECT 4, 30, repeat('d', 2000)::BLOB
) TO )" + multi +
              PlanFixture::LanceWriteOptions("overwrite"));
  Execute(db,
          R"(COPY (
  SELECT 5::BIGINT AS id, 10::INTEGER AS cat, repeat('e', 2000)::BLOB AS heavy
  UNION ALL SELECT 6, 40, repeat('f', 2000)::BLOB
  UNION ALL SELECT 7, 10, repeat('g', 2000)::BLOB
  UNION ALL SELECT 8, 50, repeat('h', 2000)::BLOB
) TO )" + multi +
              PlanFixture::LanceWriteOptions("append"));

  RequireField(db,
               ExplainPlan(db, PlanKind::Analyzed,
                           "SELECT * FROM " + multi + " WHERE id::VARCHAR LIKE '%1%'"),
               "Lance Deferred Materialization", "true");
  RequireRows(db, "SELECT id, octet_length(heavy) FROM " + multi + " WHERE id::VARCHAR LIKE '%1%'",
              {"1|2000"});
  RequireRows(db,
              "SELECT id, octet_length(heavy) FROM " + multi + " WHERE id::VARCHAR LIKE '%5%'" +
                  " OR id::VARCHAR LIKE '%7%' ORDER BY id",
              {"5|2000", "7|2000"});
}

TEST_CASE("filter and projection pushdown select the same rows as DuckDB", "[explain_assertions]") {
  PlanFixture fixture("scan_filter_pushdown");
  auto& db = fixture.Db();

  const auto dataset = LanceTestData("test_data.lance");
  const auto from = "FROM '" + dataset + "'";
  Execute(db, "CREATE TEMP TABLE baseline AS SELECT * FROM '" + dataset + "'");
  Execute(db, "PRAGMA threads=4");

  const std::vector<std::string> predicates = {"age > 30",
                                               "name IN ('Alice', 'Eve')",
                                               "age > 30 AND score < 90",
                                               "age > 30 OR score < 90",
                                               "NOT (age > 30)",
                                               "age BETWEEN 26 AND 40",
                                               "name NOT IN ('Alice', 'Eve')"};
  const std::vector<int64_t> expected = {3, 2, 2, 4, 2, 3, 3};
  REQUIRE((predicates.size() == expected.size()));
  for (duckdb::idx_t index = 0; index < predicates.size(); index++) {
    INFO("predicate: " << predicates[index]);
    REQUIRE((ScalarCount(db, "SELECT count(*) FROM '" + dataset + "' WHERE " + predicates[index]) ==
             expected[index]));
    REQUIRE((ScalarCount(db, "SELECT count(*) FROM baseline WHERE " + predicates[index]) ==
             expected[index]));
  }
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM '" + dataset + "'") == 5));

  RequireRows(db, "SELECT name FROM '" + dataset + "' WHERE age > 30 ORDER BY name",
              {"Charlie", "David", "Eve"});

  const auto bound =
      ExplainPlan(db, PlanKind::Physical, "SELECT count(*) " + from + " WHERE age > 30");
  RequireField(db, bound, "Lance Path", dataset);
  RequirePositiveField(db, bound, "Lance Exec IR Bytes");
  const auto analyzed =
      ExplainPlan(db, PlanKind::Analyzed, "SELECT count(*) " + from + " WHERE age > 30");
  RequireFieldPresent(db, analyzed, "Lance Rows Scanned");
  RequireFieldPresent(db, analyzed, "Lance Record Batches");

  const auto scan =
      ExplainPlan(db, PlanKind::Analyzed, "SELECT name " + from + " WHERE age > 30 ORDER BY name");
  RequirePositiveField(db, scan, "Lance Rows Scanned");
  RequirePositiveField(db, scan, "Lance Bytes Decoded");
  RequireFieldFragment(db, scan, "Lance Filter Pushed", "age > 30");
}

TEST_CASE("an index on the filtered column selects the dataset scanner", "[explain_assertions]") {
  PlanFixture fixture("scan_index_aware_scanner");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("scan_db");

  const auto dataset = fixture.Quoted("lake/scan_index_limit.lance");
  Execute(db, "COPY (SELECT * FROM '" + LanceTestData("test_data.lance") + "') TO " + dataset +
                  PlanFixture::LanceWriteOptions("overwrite"));
  const std::string attached = "scan_db.public.scan_index_limit";
  Execute(db, "CREATE TABLE " + attached + " LOCATION " + dataset);
  Execute(db, "CREATE INDEX name_idx ON " + attached + " USING BTREE (name)");
  const auto scan_mode = [&](const std::string& sql) {
    return PlanField(db, ExplainPlan(db, PlanKind::Analyzed, sql), "Lance Scan Mode");
  };

  REQUIRE((scan_mode("SELECT * FROM " + attached + " WHERE name = 'Alice' LIMIT 1") == "dataset"));
  REQUIRE((scan_mode("SELECT * FROM " + attached + " WHERE name = 'Alice'") == "dataset"));
  REQUIRE((scan_mode("SELECT * FROM " + attached + " WHERE age > 30") == "fragment"));
  REQUIRE((scan_mode("SELECT * FROM " + attached) == "fragment"));

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + attached +
                               " WHERE name = 'Alice' LIMIT 1)") == 1));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + dataset +
                               " WHERE age > 30 LIMIT 2 OFFSET 1)") == 2));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + attached + " WHERE name = 'Alice'") == 1));
}

TEST_CASE("LIMIT, OFFSET and TABLESAMPLE are pushed into the scan", "[explain_assertions]") {
  PlanFixture fixture("scan_limit_offset_sampling");
  auto& db = fixture.Db();

  const auto dataset = "'" + LanceTestData("test_data.lance") + "'";

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT * FROM " + dataset + " LIMIT 2)") == 2));
  REQUIRE((ScalarCount(
               db, "SELECT count(*) FROM (SELECT * FROM " + dataset + " LIMIT 2 OFFSET 1)") == 2));

  const auto bound =
      ExplainPlan(db, PlanKind::Physical, "SELECT * FROM " + dataset + " LIMIT 2 OFFSET 1");
  RequireField(db, bound, "Lance Limit Offset Pushdown", "true");
  RequireField(db, bound, "Lance Limit", "2");
  RequireField(db, bound, "Lance Offset", "1");

  RequireField(
      db, ExplainPlan(db, PlanKind::Analyzed, "SELECT * FROM " + dataset + " LIMIT 2 OFFSET 1"),
      "Lance Scan Mode", "dataset");

  RequireField(db,
               ExplainPlan(db, PlanKind::Physical,
                           "SELECT * FROM " + dataset + " TABLESAMPLE SYSTEM (10 PERCENT)"),
               "Lance Sampling Pushdown", "true");
  RequireField(db,
               ExplainPlan(db, PlanKind::Analyzed,
                           "SELECT * FROM " + dataset + " TABLESAMPLE SYSTEM (10 PERCENT)"),
               "Lance Scan Mode", "dataset");
  Execute(db, "SELECT count(*) FROM " + dataset + " TABLESAMPLE SYSTEM (100 PERCENT)");
}

TEST_CASE("LIMIT and OFFSET stay above a volatile or throwing projection", "[explain_assertions]") {
  PlanFixture fixture("scan_limit_projection");
  auto& db = fixture.Db();
  const auto dataset = "'" + LanceTestData("test_data.lance") + "'";
  Execute(db, "CREATE SEQUENCE limit_sequence");

  RequireRows(db, "SELECT nextval('limit_sequence') AS n FROM " + dataset + " LIMIT 2 OFFSET 1",
              {"2", "3"});
}

TEST_CASE("rowid point lookups use the single-threaded take scanner", "[explain_assertions]") {
  PlanFixture fixture("scan_rowid_take_scanner");
  auto& db = fixture.Db();
  const auto dataset = "'" + LanceTestData("test_data.lance") + "'";

  for (const std::string predicate : {"rowid = 2", "rowid IN (2, 0, 4)"}) {
    const auto plan =
        ExplainPlan(db, PlanKind::Analyzed, "SELECT name FROM " + dataset + " WHERE " + predicate);
    REQUIRE((PlanField(db, plan, "Lance Scan Mode") == "dataset"));
    REQUIRE((PlanField(db, plan, "Lance Scan Parallelism") == "1"));
  }
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT name FROM " + dataset +
                               " WHERE rowid IN (2, 0, 4))") == 3));
}

TEST_CASE("one gate decides every predicate shape and reports each verdict",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_semantic_gate");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("pushdown_semantic_gate.lance");

  Execute(db,
          R"(COPY (
  SELECT * FROM (VALUES
    (1, 'Alice', 'a.c'),
    (2, 'ALICE', 'a.c'),
    (3, 'a.c',   'a.c'),
    (4, 'abc',   'abc'),
    (5, 'aXc',   'zzz'),
    (6, 'zzz',   'zzz'),
    (7, 'a%',    'a.c')
  ) t(id, s, p)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));
  Execute(db, "CREATE TABLE ctl_pushdown_semantic_gate AS SELECT * FROM " + dataset);

  struct GateCase {
    std::string predicate;
    std::string verdict;
    bool pushable;
    std::vector<std::string> rows;
  };
  const std::vector<GateCase> cases = {
      {"regexp_matches(s, 'a.c', 'p')", "regexp_matches:options", false, {"a.c", "aXc", "abc"}},
      {"regexp_matches(s, p)", "regexp_matches:pattern", false, {"a.c", "abc", "zzz"}},
      {"CAST(id AS VARCHAR) = '1'", "cast:cast", false, {"Alice"}},
      {"TRY_CAST(s AS INTEGER) = 1", "cast:cast", false, {}},
      {"s LIKE 'a#%' ESCAPE '#'", "like_escape:options", false, {"a%"}},
      {"s LIKE 'a#%' ESCAPE '\\'", "like_escape:pushable", true, {}},
      {"CASE WHEN id = 1 THEN 'x' ELSE 'y' END = 'x'", "case:shape", false, {"Alice"}},
      {"regexp_matches(s, 'a.c', 'i')", "regexp_matches:pushable", true, {"a.c", "aXc", "abc"}},
      {"s ILIKE 'A%'", "~~*:pushable", true, {"ALICE", "Alice", "a%", "a.c", "aXc", "abc"}},
      {"upper(s) = 'ALICE'", "upper:function", false, {"ALICE", "Alice"}},
      {"NOT (s IS NULL)",
       "not:pushable",
       true,
       {"ALICE", "Alice", "a%", "a.c", "aXc", "abc", "zzz"}},
  };
  for (const auto& gate_case : cases) {
    INFO("predicate: " << gate_case.predicate);
    const auto plan = ExplainPlan(db, PlanKind::Physical,
                                  "SELECT s FROM " + dataset + " WHERE " + gate_case.predicate);
    RequireField(db, plan, "Lance Pushdown Verdicts", gate_case.verdict);
    if (gate_case.pushable) {
      RequirePositiveField(db, plan, "Lance Pushed Filter Parts");
    } else {
      RequireField(db, plan, "Lance Pushed Filter Parts", "0");
    }
    const auto query = "SELECT s FROM " + dataset + " WHERE " + gate_case.predicate + " ORDER BY s";
    RequireRows(db, query, gate_case.rows);
    RequireRows(
        db, "SELECT s FROM ctl_pushdown_semantic_gate WHERE " + gate_case.predicate + " ORDER BY s",
        gate_case.rows);
  }
}

TEST_CASE("LIKE patterns without ESCAPE keep backslashes literal after pushdown",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_like_literal_backslash");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("like_literal_backslash.lance");

  Execute(db,
          R"(COPY (
  SELECT * FROM (VALUES ('a%c'), ('a\c'), ('aXc'), ('a\%c')) t(s)
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const std::string select = "SELECT s FROM " + dataset + " WHERE s ";
  RequireRows(db, select + R"(LIKE '%a\%c%' ORDER BY s)", {"a\\%c", "a\\c"});
  RequireRows(db, select + R"(ILIKE '%A\%C%' ORDER BY s)", {"a\\%c", "a\\c"});
  RequireField(db, ExplainPlan(db, PlanKind::Physical, select + R"(LIKE '%a\%c%' ORDER BY s)"),
               "Lance Pushdown Verdicts", "~~:pushable");
  RequirePositiveField(db,
                       ExplainPlan(db, PlanKind::Physical, select + R"(LIKE '%a\%c%' ORDER BY s)"),
                       "Lance Pushed Filter Parts");
}

TEST_CASE("lower and upper filters stay in DuckDB and keep its Unicode case mapping",
          "[explain_assertions]") {
  PlanFixture fixture("pushdown_case_unicode");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("case_unicode.lance");
  const std::string values =
      "SELECT * FROM (VALUES ('"
      "\xC4\xB0"
      "'), ('i'), ('"
      "\xC3\x9F"
      "'), ('SS'), ('"
      "\xE1\xBA\x9E"
      "'), ('"
      "\xCE\xA3"
      "'), ('"
      "\xCF\x83"
      "'), ('"
      "\xCF\x82"
      "')) t(s)";
  Execute(db, "COPY (" + values + ") TO " + dataset + PlanFixture::LanceWriteOptions("overwrite"));

  const auto count_where = [&](const std::string& predicate) {
    return ScalarCount(db, "SELECT count(*) FROM " + dataset + " WHERE " + predicate);
  };
  const auto query = [&](const std::string& predicate) {
    return "SELECT s FROM " + dataset + " WHERE " + predicate + " ORDER BY s";
  };
  RequireRows(db, query("lower(s) = 'i'"), {"i", "\xC4\xB0"});
  RequireRows(db,
              query("upper(s) = '"
                    "\xE1\xBA\x9E"
                    "'"),
              {"\xC3\x9F", "\xE1\xBA\x9E"});
  RequireRows(db, query("upper(s) = 'SS'"), {"SS"});
  REQUIRE((count_where("lower(s) = 'i'") == 2));
  REQUIRE((count_where("upper(s) = '"
                       "\xE1\xBA\x9E"
                       "'") == 2));
  REQUIRE((count_where("upper(s) = 'SS'") == 1));
  for (const auto& predicate : {"lower(s) = 'i'", "upper(s) = 'SS'"}) {
    RequireField(db, ExplainPlan(db, PlanKind::Physical, query(predicate)),
                 "Lance Pushed Filter Parts", "0");
  }
}

TEST_CASE("exec pushdown refuses a non-reproducible cast in GROUP BY", "[explain_assertions]") {
  PlanFixture fixture("exec_pushdown_cast_group_fallback");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("cast_group_fallback.lance");
  Execute(db,
          R"(COPY (
  SELECT TIMESTAMP '2020-01-01 00:00:00' AS ts, 1::BIGINT AS v
  UNION ALL SELECT TIMESTAMP '2020-01-01 12:00:00', 2::BIGINT
  UNION ALL SELECT TIMESTAMP '2020-01-02 00:00:00', 3::BIGINT
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));

  const std::string query =
      "SELECT CAST(ts AS VARCHAR) AS t, count(*) AS c FROM " + dataset + " GROUP BY t ORDER BY t";
  const auto plan = ExplainPlan(db, PlanKind::Physical, query);
  const auto names = PlanFields(db, plan, "name");
  REQUIRE((std::find(names.begin(), names.end(), "__LANCE_EXEC") == names.end()));
  RequireRows(db, query,
              {"2020-01-01 00:00:00|1", "2020-01-01 12:00:00|1", "2020-01-02 00:00:00|1"});
}

TEST_CASE("TPC-H Q1 is one Lance exec operator and returns the same groups",
          "[explain_assertions]") {
  PlanFixture fixture("exec_pushdown_tpch_q1_explain");
  auto& db = fixture.Db();
  const std::string lineitem = "'" + LanceTestData("tpch_sf0_01/lineitem.lance") + "'";

  const std::string query =
      "SELECT l_returnflag, l_linestatus, sum(l_quantity) AS sum_qty,"
      " sum(l_extendedprice) AS sum_base_price,"
      " sum(l_extendedprice * (1 - l_discount)) AS sum_disc_price,"
      " sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)) AS sum_charge,"
      " count(*) AS count_order"
      " FROM " +
      lineitem +
      " WHERE l_shipdate <= CAST('1998-09-02' AS date)"
      " GROUP BY l_returnflag, l_linestatus"
      " ORDER BY l_returnflag, l_linestatus";

  RequirePositiveField(db, ExplainPlan(db, PlanKind::Physical, query), "Lance Exec IR Bytes");

  RequireRows(db, query,
              {"A|F|380456.00|532348211.65|505822441.4861|526165934.000839|14876",
               "N|F|8971.00|12384801.37|11798257.2080|12282485.056933|348",
               "N|O|742802.00|1041502841.45|989737518.6346|1029418531.523350|29181",
               "R|F|381449.00|534594445.35|507996454.4067|528524219.358903|14902"});
}

TEST_CASE("the optimizer reads the dataset row count and answers count(*) without a scan",
          "[explain_assertions]") {
  PlanFixture fixture("optimizer_statistics_cardinality");
  auto& db = fixture.Db();
  const std::string dataset = "'" + LanceTestData("test_data.lance") + "'";

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + dataset) == 5));
  RequireField(db, ExplainPlan(db, PlanKind::Physical, "SELECT * FROM " + dataset),
               "Estimated Cardinality", "5");

  const auto count_plan = ExplainPlan(db, PlanKind::Physical, "SELECT count(*) FROM " + dataset);
  const auto operators = PlanFields(db, count_plan, "name");
  INFO("operators: " << count_plan);
  REQUIRE((std::find(operators.begin(), operators.end(), "COLUMN_DATA_SCAN") != operators.end()));
  REQUIRE(PlanFields(db, count_plan, "Lance Path").empty());
}

TEST_CASE("no dataset handle is retained, so every statement opens the dataset fresh",
          "[explain_assertions]") {
  PlanFixture fixture("dataset_no_cache");
  auto& db = fixture.Db();
  Execute(db, "PRAGMA threads=4");

  const auto first = fixture.Quoted("no_cache_a.lance");
  const auto second = fixture.Quoted("no_cache_b.lance");
  Execute(db, "COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s) TO " + first +
                  PlanFixture::LanceWriteOptions("overwrite"));
  Execute(db, "COPY (SELECT 10::BIGINT AS id, 'x'::VARCHAR AS s) TO " + second +
                  PlanFixture::LanceWriteOptions("overwrite"));
  const auto cache_hit = [&](const std::string& dataset) {
    return PlanField(db, ExplainPlan(db, PlanKind::Physical, "SELECT * FROM " + dataset),
                     "Lance Dataset Cache Hit");
  };

  REQUIRE((cache_hit(first) == "false"));
  REQUIRE((cache_hit(second) == "false"));
  REQUIRE((cache_hit(first) == "false"));
  REQUIRE((cache_hit(second) == "false"));

  Execute(db, "ATTACH '" + fixture.Directory() + "' AS cache_ns (TYPE LANCE)");
  Execute(db, "INSERT INTO cache_ns.public.no_cache_a VALUES (2::BIGINT, 'b'::VARCHAR)");

  REQUIRE((cache_hit(first) == "false"));
  REQUIRE((cache_hit(second) == "false"));

  RequireRows(db, "SELECT id, s FROM " + first + " ORDER BY id", {"1|a", "2|b"});
  Execute(db, "DETACH cache_ns");
  RequireRows(db, "SELECT name FROM '" + LanceTestData("test_data.lance") + "' ORDER BY id LIMIT 1",
              {"Alice"});
}

TEST_CASE("the Lance session is shared per database across connections", "[explain_assertions]") {
  PlanFixture fixture("session_cache_scope");
  auto& db = fixture.Db();
  auto peer = fixture.PeerConnection();
  const std::string read = "SELECT count(*) FROM '" + LanceTestData("test_data.lance") + "'";

  const auto first = AnalyzeProfile(db, read);
  const auto second = AnalyzeProfile(peer, read);
  REQUIRE((ProfileField(first, "scope") == "database_shared"));
  REQUIRE((ProfileField(second, "scope") == "database_shared"));
  REQUIRE((ProfileField(first, "shared_session_id") == ProfileField(second, "shared_session_id")));
  REQUIRE((ProfileField(first, "object_cache_hit") == "false"));
  REQUIRE((ProfileField(second, "object_cache_hit") == "true"));

  const auto write = [&](const std::string& values, const std::string& mode) {
    return "COPY (SELECT " + values + "::BIGINT AS id) TO " +
           fixture.Quoted("session_cache_scope_write.lance") + PlanFixture::LanceWriteOptions(mode);
  };
  REQUIRE(
      (ProfileField(AnalyzeProfile(db, write("1", "overwrite")), "object_cache_hit") == "false"));
  REQUIRE((ProfileField(AnalyzeProfile(peer, write("2", "append")), "object_cache_hit") == "true"));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " +
                               fixture.Quoted("session_cache_scope_write.lance")) == 2));
}

TEST_CASE("a table of one-row fragments is scanned through the dataset scanner",
          "[explain_assertions]") {
  PlanFixture fixture("scan_small_fragments");
  auto& db = fixture.Db();
  const auto path = fixture.Quoted("small_fragments.lance");
  Execute(db, "COPY (SELECT 0::BIGINT AS id) TO " + path + " (FORMAT lance, mode 'overwrite')");
  for (int32_t id = 1; id < 260; id++) {
    Execute(db, "COPY (SELECT " + std::to_string(id) + "::BIGINT AS id) TO " + path +
                    " (FORMAT lance, mode 'append')");
  }

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + path) == 260));
  const auto analyzed = ExplainPlan(db, PlanKind::Analyzed, "SELECT sum(id) FROM " + path);
  REQUIRE((PlanField(db, analyzed, "Lance Scan Mode") == "dataset"));
  REQUIRE((PlanField(db, analyzed, "Lance Scan Parallelism") == "1"));
  REQUIRE((PlanField(db, analyzed, "Lance Fragment Readahead") == "64"));

  Execute(db, "SET lance_small_fragment_readahead = 8");
  const auto lowered = ExplainPlan(db, PlanKind::Analyzed, "SELECT sum(id) FROM " + path);
  REQUIRE((PlanField(db, lowered, "Lance Fragment Readahead") == "8"));
  Execute(db, "SET lance_small_fragment_readahead = 64");

  Execute(db, "COPY (SELECT range::BIGINT AS id FROM range(100000)) TO " + path +
                  " (FORMAT lance, mode 'append')");
  const auto mixed = ExplainPlan(db, PlanKind::Analyzed, "SELECT sum(id) FROM " + path);
  REQUIRE((PlanField(db, mixed, "Lance Scan Mode") == "fragment"));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM " + path) == 100260));
}

namespace {

double ScanWallMilliseconds(duckdb::Connection& connection, const std::string& sql) {
  const auto plan = ExplainPlan(connection, PlanKind::Analyzed, sql);
  const auto text = PlanField(connection, plan, "Lance Scan Wall");
  REQUIRE((text.size() > 2));
  REQUIRE((text.substr(text.size() - 2) == "ms"));
  return std::stod(text.substr(0, text.size() - 2));
}

}

TEST_CASE("the scan wall clock stops when the scan ends, not when the statement ends",
          "[explain_assertions]") {
  PlanFixture fixture("scan_wall_isolation");
  auto& db = fixture.Db();
  Execute(db, "PRAGMA threads = 4");
  const auto path = fixture.Quoted("scan_wall_isolation.lance");
  Execute(db, "COPY (SELECT range::BIGINT AS id FROM range(2000)) TO " + path +
                  " (FORMAT lance, mode 'overwrite')");

  const auto layout = ExplainPlan(db, PlanKind::Analyzed, "SELECT sum(id) FROM " + path);
  REQUIRE((PlanField(db, layout, "Lance Scan Mode") == "fragment"));
  REQUIRE((PlanField(db, layout, "Lance Scan Parallelism") == "1"));

  const auto scanned_only = ScanWallMilliseconds(db, "SELECT sum(id) FROM " + path);
  const auto with_downstream = ScanWallMilliseconds(
      db, "SELECT count(*) FROM (SELECT t.id FROM " + path + " t, range(200) ORDER BY t.id)");

  INFO("scan only " << scanned_only << "ms, with downstream " << with_downstream << "ms");
#ifdef HYLEON_TEST_SANITIZED
  SUCCEED("wall-clock ratio is not meaningful under AddressSanitizer");
#else
  REQUIRE((with_downstream <= scanned_only * 5.0 + 20.0));
#endif
}

}
