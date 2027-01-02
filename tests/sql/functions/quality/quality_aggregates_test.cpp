#include "catch.hpp"

#include <filesystem>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace hyleon::sql;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::QueryRowsAsText;

std::string SingleRow(duckdb::Connection& session, const std::string& sql) {
  const auto rows = QueryRowsAsText(session, sql);
  REQUIRE((rows.size() == 1));
  return rows[0];
}

}

TEST_CASE("frame_rate_stats skips NULL timestamps and captures the first non-NULL parameter",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, round(r.fps_median, 6), round(r.fps_effective, 6) FROM (SELECT "
      "frame_rate_stats(t, p) AS r FROM (VALUES (NULL::DOUBLE, NULL::DOUBLE), (0.0, NULL::DOUBLE), "
      "(1.0 / 30, 0.2), (2.0 / 30, 0.2), (3.0 / 30, 0.2)) frames(t, p))");
  REQUIRE((row == "4|30.0|30.0"));
}

TEST_CASE("frame_rate_stats is NULL when every timestamp is NULL", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((SingleRow(session,
                     "SELECT frame_rate_stats(t, 0.2) IS NULL FROM (VALUES (NULL::DOUBLE), "
                     "(NULL::DOUBLE)) frames(t)") == "true"));
}

TEST_CASE("timestamp_axis_stats skips rows with a NULL axis", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, r.non_monotonic, r.ns_regressions, r.over_tolerance, round(r.fps, 6) FROM "
      "(SELECT timestamp_axis_stats(t, ns, 0.5) AS r FROM (VALUES "
      "(0.0::DOUBLE, 1700000000000000000::BIGINT), (1.0 / 30, 1700000033333333333), "
      "(NULL::DOUBLE, 1700000066666666666), (2.0 / 30, 1700000066666666666), "
      "(3.0 / 30, 1700000100000000000)) frames(t, ns))");
  REQUIRE((row == "4|0|0|3|30.0"));
}

TEST_CASE("stamp_pair_delta skips rows with a NULL side", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, r.worst_frame_index, round(r.max_ms, 6) FROM (SELECT stamp_pair_delta(l, "
      "rr) AS r FROM (VALUES (1000000::BIGINT, 1000000::BIGINT), (2000000, 2000400), "
      "(NULL::BIGINT, 3000000), (4000000, 4000500)) frames(l, rr))");
  REQUIRE((row == "3|2|0.0005"));
}

TEST_CASE("index_continuity keeps the source index of a missing source", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, r.frame_index_mismatches, r.first_bad_frame, "
      "r.source_frame_index_mismatches, r.first_bad_source_frame, r.has_source FROM (SELECT "
      "index_continuity(f, s) AS r FROM (VALUES (0::BIGINT, 0::BIGINT), (1, 1), "
      "(2, NULL::BIGINT), (3, 4), (NULL::BIGINT, 5)) frames(f, s))");
  REQUIRE((row == "4|0|-1|2|2|true"));
}

TEST_CASE("sample_rate_stats reports the rate across a skipped row", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.samples, r.ranges, r.usable_ranges, round(r.measured_hz, 6), "
      "round(r.missing_ratio, 6) FROM (SELECT sample_rate_stats(t, 1000.0) AS r FROM (VALUES "
      "(0::BIGINT), (1000000), (2000000), (NULL::BIGINT), (4000000)) imu(t))");
  REQUIRE((row == "4|1|1|750.0|0.25"));
}

TEST_CASE("sample_rate_stats refuses a range that spans more than an int64 of nanoseconds",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "SELECT sample_rate_stats(t, 1000.0) FROM (VALUES (-4611686018427387904::BIGINT), "
      "(0::BIGINT), (9223372036854775807::BIGINT)) imu(t)",
      "the longest span a BIGINT carries");
  const auto row = SingleRow(
      session,
      "SELECT r.samples, r.ranges, r.usable_ranges, r.measured_hz > 0, r.missing_ratio > 0.99 "
      "FROM (SELECT sample_rate_stats(t, 1.0) AS r FROM (VALUES (0::BIGINT), "
      "(9223372036854775807::BIGINT)) imu(t))");
  REQUIRE((row == "2|1|1|true|true"));
}

TEST_CASE("adjacent_duplicate_stats maps NULL list elements to NaN", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, r.adjacent_pairs, r.duplicates FROM (SELECT adjacent_duplicate_stats(v) AS "
      "r FROM (VALUES ([1.0, 2.0]::DOUBLE[]), (NULL::DOUBLE[]), ([1.0, 2.0]), "
      "([1.0, NULL])) samples(v))");
  REQUIRE((row == "3|2|1"));
}

TEST_CASE("timestamp_coverage captures the first non-NULL window", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.samples, r.ranges, round(r.head_gap_ms, 6), round(r.tail_gap_ms, 6) FROM (SELECT "
      "timestamp_coverage(t, s, e) AS r FROM (VALUES "
      "(1000000000::BIGINT, NULL::BIGINT, NULL::BIGINT), (2000000000, 1000000000, 5000000000), "
      "(3000000000, 1000000000, 5000000000), (4000000000, 1000000000, 5000000000)) imu(t, s, e))");
  REQUIRE((row == "4|1|0.0|1000.0"));
}

TEST_CASE("stamp_spread counts a frame only when two roles carry a timestamp",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, r.exceeded, round(r.max_spread_ms, 6) FROM (SELECT stamp_spread(v, d, p, "
      "10.0) AS r FROM (VALUES (1000000000::BIGINT, 1001000000::BIGINT, NULL::BIGINT), "
      "(2000000000, 2000000000, NULL), (NULL, NULL, 3000000000), "
      "(4000000000, 4000000000, NULL)) frames(v, d, p))");
  REQUIRE((row == "3|0|1.0"));
}

TEST_CASE("stamp_spread counts the int64 minimum as a timestamp, not as a missing role",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT r.rows, r.exceeded, round(r.max_spread_ms, 3) FROM (SELECT stamp_spread(v, d, p, "
      "10.0) AS r FROM (VALUES ((-9223372036854775807::BIGINT - 1), 2000::BIGINT, NULL::BIGINT), "
      "(1000::BIGINT, 2000::BIGINT, NULL::BIGINT)) frames(v, d, p))");
  REQUIRE((row == "2|1|9223372036854.777"));
}

TEST_CASE("trajectory_smoothness skips frames with a NULL timestamp", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT len(r), r[1].frame_index FROM (SELECT trajectory_smoothness(t, p, q) AS r FROM "
      "(VALUES (TIMESTAMP_NS '1970-01-01 00:00:00', [0.0, 0.0, 0.0]::DOUBLE[], [0.0, 0.0, 0.0, "
      "1.0]::DOUBLE[]), "
      "(NULL::TIMESTAMP_NS, [1.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0]), "
      "(TIMESTAMP_NS '1970-01-01 00:00:00.033333333', [1.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0]), "
      "(TIMESTAMP_NS '1970-01-01 00:00:00.066666666', [2.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0])) "
      "frames(t, p, q))");
  REQUIRE((row == "3|0"));
}

TEST_CASE("trajectory_smoothness is NULL when every frame is NULL", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((SingleRow(session,
                     "SELECT trajectory_smoothness(t, p, q) IS NULL FROM (VALUES "
                     "(NULL::TIMESTAMP_NS, [0.0, 0.0, 0.0]::DOUBLE[], "
                     "[0.0, 0.0, 0.0, 1.0]::DOUBLE[])) frames(t, p, q)") == "true"));
}

TEST_CASE("trajectory_smoothness normalizes large finite quaternions", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT round(r[2].rot_deg, 3) FROM (SELECT trajectory_smoothness(t, p, q) AS r FROM "
      "(VALUES (TIMESTAMP_NS '1970-01-01 00:00:00', [0.0, 0.0, 0.0]::DOUBLE[], "
      "[0.0, 0.0, 0.0, 1e200]::DOUBLE[]), "
      "(TIMESTAMP_NS '1970-01-01 00:00:00.033333333', [0.0, 0.0, 0.0], "
      "[1e200, 0.0, 0.0, 0.0]::DOUBLE[])) frames(t, p, q))");
  REQUIRE((row == "180.0"));
}

TEST_CASE("hand_keypoints_smoothness skips frames with a NULL timestamp", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto row = SingleRow(
      session,
      "SELECT len(r), r[1].frame_index FROM (SELECT hand_keypoints_smoothness(t, k, v) AS r FROM "
      "(VALUES (TIMESTAMP_NS '1970-01-01 00:00:00', repeat([1.0::DOUBLE], 63), TRUE), "
      "(NULL::TIMESTAMP_NS, repeat([1.0::DOUBLE], 63), TRUE), "
      "(TIMESTAMP_NS '1970-01-01 00:00:00.033333333', repeat([1.0::DOUBLE], 63), NULL::BOOLEAN), "
      "(TIMESTAMP_NS '1970-01-01 00:00:00.066666666', repeat([1.0::DOUBLE], 63), FALSE)) "
      "frames(t, k, v))");
  REQUIRE((row == "3|0"));
}

TEST_CASE("hand_keypoints_smoothness is NULL when every frame is NULL", "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE((SingleRow(session,
                     "SELECT hand_keypoints_smoothness(t, k, v) IS NULL FROM (VALUES "
                     "(NULL::TIMESTAMP_NS, repeat([1.0::DOUBLE], 63), TRUE)) "
                     "frames(t, k, v)") == "true"));
}

TEST_CASE("trajectory_smoothness writes every field of every row of every group",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto rows = QueryRowsAsText(
      session,
      "SELECT g, len(r), r[1].frame_index, r[2].frame_index, isnan(r[2].speed), "
      "isnan(r[2].se3_trans) FROM (SELECT g, trajectory_smoothness(t, p, q) AS r FROM ("
      "VALUES (0, TIMESTAMP_NS '1970-01-01 00:00:00', [0.0, 0.0, 0.0]::DOUBLE[], "
      "[0.0, 0.0, 0.0, 1.0]::DOUBLE[]), "
      "(0, TIMESTAMP_NS '1970-01-01 00:00:00.5', [1.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0]), "
      "(1, TIMESTAMP_NS '1970-01-01 00:00:00', [0.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0]), "
      "(1, TIMESTAMP_NS '1970-01-01 00:00:01', [2.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0])) "
      "frames(g, t, p, q) GROUP BY g ORDER BY g) q");
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0] == "0|2|0|1|true|true"));
  REQUIRE((rows[1] == "1|2|0|1|true|true"));
}

TEST_CASE("hand_keypoints_smoothness writes every field of every row of every group",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto rows = QueryRowsAsText(
      session,
      "SELECT g, len(r), r[1].frame_index, r[2].frame_index, isnan(r[2].max_speed), "
      "isnan(r[2].abnormal_060) FROM (SELECT g, hand_keypoints_smoothness(t, k, v) AS r FROM ("
      "VALUES (0, TIMESTAMP_NS '1970-01-01 00:00:00', repeat([1.0::DOUBLE], 63), TRUE), "
      "(0, TIMESTAMP_NS '1970-01-01 00:00:00.5', repeat([2.0::DOUBLE], 63), TRUE), "
      "(1, TIMESTAMP_NS '1970-01-01 00:00:00', repeat([1.0::DOUBLE], 63), TRUE), "
      "(1, TIMESTAMP_NS '1970-01-01 00:00:01', repeat([3.0::DOUBLE], 63), FALSE)) "
      "frames(g, t, k, v) GROUP BY g ORDER BY g) q");
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0] == "0|2|0|1|true|true"));
  REQUIRE((rows[1] == "1|2|0|1|true|true"));
}

TEST_CASE("frame_rate_stats refuses a timestamp gap no int64 nanosecond span carries",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "SELECT frame_rate_stats(t, 0.2) FROM (VALUES (0.0::DOUBLE), (9.3e9), (1.86e10)) v(t)",
      "beyond the range a time span carries");
  ExecuteExpectErrorContaining(
      session,
      "SELECT frame_rate_stats(t, 0.2) FROM (VALUES (0.0::DOUBLE), ('nan'::DOUBLE), "
      "('nan'::DOUBLE)) v(t)",
      "is not finite");
}

TEST_CASE("timestamp_axis_stats refuses a timestamp gap no int64 nanosecond span carries",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "SELECT timestamp_axis_stats(t, ns, 0.5) FROM (VALUES (0.0::DOUBLE, 0::BIGINT), (9.3e9, "
      "1000000000), (1.86e10, 2000000000)) v(t, ns)",
      "beyond the range a time span carries");
}

TEST_CASE("adjacent_duplicate_stats refuses widths that differ across parallel states",
          "[quality_aggregates]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const ::hyleon::testing::ScratchPath path(std::filesystem::temp_directory_path() /
                                            "hyleon_adjacent_duplicate_width_mismatch.parquet");
  Run(session,
      "COPY (SELECT CASE WHEN i < 4096 THEN [1.0, 2.0]::DOUBLE[] ELSE "
      "[1.0, 2.0, 3.0, 4.0] END AS sample FROM range(8192) t(i)) TO '" +
          static_cast<std::string>(path) + "' (FORMAT parquet, row_group_size 4096)");
  Run(session, "SET threads=4");
  ExecuteExpectErrorContaining(session,
                               "SELECT adjacent_duplicate_stats(sample) FROM read_parquet('" +
                                   static_cast<std::string>(path) + "')",
                               "adjacent_duplicate_stats needs one width per input");
}
