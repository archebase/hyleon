#include "catch.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::Run;

std::string ReferencePicksSql(int32_t channel_id, int64_t start_ns, int64_t end_ns,
                              double sample_fps) {
  return "WITH seg AS (\n"
         "  SELECT frame_index, gop_index, frame_index_in_gop, log_time_ns,\n"
         "         row_number() OVER (ORDER BY frame_index) - 1 AS ridx, count(*) OVER () AS n,\n"
         "         (SELECT nominal_fps FROM mcap_topic WHERE episode_id = 'ep' AND channel_id = " +
         std::to_string(channel_id) +
         ") AS fps\n"
         "  FROM mcap_video_frame\n"
         "  WHERE episode_id = 'ep' AND channel_id = " +
         std::to_string(channel_id) + "\n    AND log_time_ns >= " + std::to_string(start_ns) +
         " AND log_time_ns < " + std::to_string(end_ns) +
         "\n), bounds AS (SELECT min(ridx) AS s, max(ridx) AS e, any_value(fps) AS fps FROM seg),\n"
         "trimmed AS (\n"
         "  SELECT s + CASE WHEN (e - s) >= 8 THEN CAST(round((e - s) * 0.05) AS BIGINT) ELSE 0 "
         "END AS s2,\n"
         "         e - CASE WHEN (e - s) >= 8 THEN CAST(round((e - s) * 0.05) AS BIGINT) ELSE 0 "
         "END AS e2,\n"
         "         fps\n  FROM bounds\n"
         "), counted AS (\n"
         "  SELECT s2, e2, fps, e2 - s2 + 1 AS total,\n"
         "         greatest(1, least(e2 - s2 + 1, 8, CAST(round((e2 - s2 + 1) / fps * " +
         std::to_string(sample_fps) +
         ") AS BIGINT))) AS cnt\n  FROM trimmed\n"
         "), anchored AS (\n"
         "  SELECT s2, e2, total, cnt,\n"
         "         greatest(1, least(CAST(round(greatest(fps, 1.0) * 0.15) AS BIGINT), "
         "CAST(round(total * 0.12) AS BIGINT))) AS near\n  FROM counted\n"
         "), picks AS (\n"
         "  SELECT list_sort(list_distinct(\n"
         "           CASE WHEN cnt <= 1 THEN [CAST((s2 + total / 2) AS BIGINT)]\n"
         "                WHEN cnt >= 4 THEN list_concat(\n"
         "                  list_concat([s2, least(e2, s2 + near)], [greatest(s2, e2 - near), "
         "e2]),\n"
         "                  list_transform(range(1, cnt - 3), lambda i: CAST(round(s2 + (e2 - s2) "
         "* "
         "i / (cnt - 3)) AS BIGINT)))\n"
         "                ELSE list_transform(range(0, cnt), lambda i: CAST(round(s2 + i * (total "
         "- "
         "1) / (cnt - 1)) AS BIGINT))\n"
         "           END)) AS pick\n  FROM anchored\n"
         "), numbered AS (SELECT unnest(pick) AS ridx, generate_subscripts(pick, 1) - 1 AS ord "
         "FROM "
         "picks)\n"
         "SELECT n.ord, s.frame_index, s.gop_index, s.frame_index_in_gop, s.log_time_ns\n"
         "FROM seg s JOIN numbered n ON n.ridx = s.ridx\n"
         "ORDER BY n.ord";
}

std::string SegmentFramesSql(int32_t channel_id, int64_t start_ns, int64_t end_ns,
                             double sample_fps) {
  return "SELECT * FROM segment_frames(\n"
         "  (SELECT f.episode_id, f.channel_id, f.frame_index, f.gop_index, "
         "f.frame_index_in_gop,\n"
         "          f.log_time_ns, t.nominal_fps\n"
         "     FROM mcap_video_frame f JOIN mcap_topic t USING (episode_id, channel_id)),\n"
         "  'ep', " +
         std::to_string(channel_id) + ", " + std::to_string(start_ns) + ", " +
         std::to_string(end_ns) + ", 0.05, 8, " + std::to_string(sample_fps) + ")";
}

void CreateDesignDocTables(duckdb::Connection& session) {
  Run(session,
      "CREATE TABLE mcap_video_frame(episode_id VARCHAR, channel_id INTEGER, frame_index "
      "BIGINT, gop_index INTEGER, frame_index_in_gop INTEGER, log_time_ns BIGINT)");
  Run(session,
      "CREATE TABLE mcap_topic(episode_id VARCHAR, channel_id INTEGER, nominal_fps DOUBLE, "
      "width INTEGER, height INTEGER)");
}

struct FrameRun {
  int64_t first_frame = 0;
  duckdb::idx_t count = 0;
  int64_t start_ns = 0;
  double fps = 0;
};

void InsertFrames(duckdb::Connection& session, int32_t channel_id, const FrameRun& run) {
  std::string values;
  const auto frame_period_ns = static_cast<int64_t>(1000000000.0 / run.fps);
  for (duckdb::idx_t index = 0; index < run.count; index++) {
    if (index > 0) {
      values += ", ";
    }
    const auto frame_index = run.first_frame + static_cast<int64_t>(index);
    values += "('ep', " + std::to_string(channel_id) + ", " + std::to_string(frame_index) + ", " +
              std::to_string(frame_index / 20) + ", " + std::to_string(frame_index % 20) + ", " +
              std::to_string(run.start_ns + static_cast<int64_t>(index) * frame_period_ns) + ")";
  }
  Run(session, "INSERT INTO mcap_video_frame VALUES " + values);
}

void InsertTopic(duckdb::Connection& session, int32_t channel_id, double nominal_fps) {
  Run(session, "INSERT INTO mcap_topic VALUES ('ep', " + std::to_string(channel_id) + ", " +
                   std::to_string(nominal_fps) + ", 1920, 1200)");
}

duckdb::unique_ptr<duckdb::Connection> OpenSession(duckdb::DuckDB& engine) {
  engine.LoadStaticExtension<duckdb::HyleonExtension>();
  auto session = duckdb::make_uniq<duckdb::Connection>(engine);
  CreateDesignDocTables(*session);
  return session;
}

}

TEST_CASE("the sampler picks the frames the production rule picks", "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1793072517191876754LL;
  constexpr int64_t END_NS = 1793072521191876754LL;
  constexpr double NominalFps = 30.047521827947122;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, NominalFps);
  InsertFrames(*session, CHANNEL, {301, 120, START_NS, NominalFps});

  const auto picks = QueryRowsAsText(*session, SegmentFramesSql(CHANNEL, START_NS, END_NS, 2.0));
  REQUIRE((picks.size() == 7));
  std::vector<std::string> frame_indices;
  for (const auto& row : picks) {
    const auto first = row.find('|');
    const auto second = row.find('|', first + 1);
    frame_indices.push_back(row.substr(first + 1, second - first - 1));
  }
  REQUIRE(
      (frame_indices == std::vector<std::string>{"307", "312", "334", "361", "387", "409", "414"}));
  for (size_t index = 0; index < picks.size(); index++) {
    REQUIRE((picks[index].rfind(std::to_string(index) + "|", 0) == 0));
  }
  REQUIRE((picks == QueryRowsAsText(*session, ReferencePicksSql(CHANNEL, START_NS, END_NS, 2.0))));
}

TEST_CASE("a window shorter than the trim threshold is not trimmed", "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1000000000LL;
  constexpr int64_t END_NS = 2000000000LL;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, 30.0);
  InsertFrames(*session, CHANNEL, {0, 5, START_NS, 30.0});

  const auto picks = QueryRowsAsText(*session, SegmentFramesSql(CHANNEL, START_NS, END_NS, 2.0));
  REQUIRE((picks.size() == 1));
  REQUIRE((picks[0].rfind("0|2|0|2|", 0) == 0));
  REQUIRE((picks == QueryRowsAsText(*session, ReferencePicksSql(CHANNEL, START_NS, END_NS, 2.0))));
}

TEST_CASE("fewer than four picks are spread over the window", "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1000000000LL;
  constexpr int64_t END_NS = 5000000000LL;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, 9.0);
  InsertFrames(*session, CHANNEL, {0, 20, START_NS, 9.0});

  const auto two = QueryRowsAsText(*session, SegmentFramesSql(CHANNEL, START_NS, END_NS, 1.0));
  REQUIRE((two.size() == 2));
  REQUIRE((two == QueryRowsAsText(*session, ReferencePicksSql(CHANNEL, START_NS, END_NS, 1.0))));

  const auto three = QueryRowsAsText(*session, SegmentFramesSql(CHANNEL, START_NS, END_NS, 1.5));
  REQUIRE((three.size() == 3));
  REQUIRE((three == QueryRowsAsText(*session, ReferencePicksSql(CHANNEL, START_NS, END_NS, 1.5))));
}

TEST_CASE("a window with no frames produces no picks", "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1000000000LL;
  constexpr int64_t END_NS = 2000000000LL;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, 30.0);

  REQUIRE(QueryRowsAsText(*session, SegmentFramesSql(CHANNEL, START_NS, END_NS, 2.0)).empty());

  InsertFrames(*session, CHANNEL, {0, 10, 3000000000LL, 30.0});
  REQUIRE(QueryRowsAsText(*session, SegmentFramesSql(CHANNEL, START_NS, END_NS, 2.0)).empty());

  const auto error =
      ExecuteExpectError(*session,
                         "SELECT * FROM segment_frames((SELECT * FROM "
                         "mcap_video_frame), 'ep', 2, NULL, 2000000000, 0.05, 8, 2.0)");
  REQUIRE((error.find("start_ns must not be NULL") != std::string::npos));
}

TEST_CASE("a missing input column is named with the table it comes from",
          "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1000000000LL;
  constexpr int64_t END_NS = 2000000000LL;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, 30.0);
  InsertFrames(*session, CHANNEL, {0, 10, START_NS, 30.0});

  const auto no_fps = ExecuteExpectError(
      *session,
      "SELECT * FROM segment_frames((SELECT f.episode_id, f.channel_id, "
      "f.frame_index, f.gop_index, f.frame_index_in_gop, f.log_time_ns FROM "
      "mcap_video_frame f), 'ep', 2, " +
          std::to_string(START_NS) + ", " + std::to_string(END_NS) + ", 0.05, 8, 2.0)");
  REQUIRE((no_fps.find("missing column 'nominal_fps'") != std::string::npos));
  REQUIRE((no_fps.find("mcap_topic") != std::string::npos));

  const auto no_log_time = ExecuteExpectError(
      *session,
      "SELECT * FROM segment_frames((SELECT episode_id, channel_id, frame_index, "
      "gop_index, frame_index_in_gop FROM mcap_video_frame), 'ep', 2, " +
          std::to_string(START_NS) + ", " + std::to_string(END_NS) + ", 0.05, 8, 2.0)");
  REQUIRE((no_log_time.find("missing column 'log_time_ns'") != std::string::npos));
  REQUIRE((no_log_time.find("mcap_video_frame") != std::string::npos));
}

TEST_CASE("a missing positional argument is named with the function that refused it",
          "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1000000000LL;
  constexpr int64_t END_NS = 2000000000LL;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, 30.0);
  InsertFrames(*session, CHANNEL, {0, 10, START_NS, 30.0});

  const std::string frames =
      "(SELECT f.episode_id, f.channel_id, f.frame_index, f.gop_index, f.frame_index_in_gop, "
      "f.log_time_ns, t.nominal_fps FROM mcap_video_frame f JOIN mcap_topic t USING "
      "(episode_id, channel_id))";
  const std::string channel = std::to_string(CHANNEL);
  const std::string start = std::to_string(START_NS);
  const std::string end = std::to_string(END_NS);
  const std::string head = "SELECT * FROM segment_frames(" + frames;

  const std::vector<std::pair<std::string, std::string>> cases = {
      {head + ", 'ep', " + channel + ", NULL, " + end + ", 0.05, 8, 2.0)", "start_ns"},
      {head + ", 'ep', " + channel + ", " + start + ", NULL, 0.05, 8, 2.0)", "end_ns"},
      {head + ", 'ep', " + channel + ", " + start + ", " + end + ", NULL, 8, 2.0)", "trim_ratio"},
      {head + ", 'ep', " + channel + ", " + start + ", " + end + ", 0.05, NULL, 2.0)",
       "max_frames"},
      {head + ", 'ep', " + channel + ", " + start + ", " + end + ", 0.05, 8, NULL)", "sample_fps"},
  };
  for (const auto& [sql, parameter] : cases) {
    const auto error = ExecuteExpectError(*session, sql);
    REQUIRE(
        (error.find("segment_frames: " + parameter + " must not be NULL") != std::string::npos));
  }
}

TEST_CASE("an enormous sample_fps still picks the frames the cap allows",
          "[mcap_segment_sampler]") {
  constexpr int32_t CHANNEL = 2;
  constexpr int64_t START_NS = 1000000000LL;
  constexpr int64_t END_NS = 5000000000LL;

  duckdb::DuckDB engine(nullptr);
  auto session = OpenSession(engine);
  InsertTopic(*session, CHANNEL, 30.0);
  InsertFrames(*session, CHANNEL, {0, 120, START_NS, 30.0});

  const std::string frames =
      "(SELECT f.episode_id, f.channel_id, f.frame_index, f.gop_index, f.frame_index_in_gop, "
      "f.log_time_ns, t.nominal_fps FROM mcap_video_frame f JOIN mcap_topic t USING "
      "(episode_id, channel_id))";
  const std::string head = "SELECT * FROM segment_frames(" + frames + ", 'ep', 2, " +
                           std::to_string(START_NS) + ", " + std::to_string(END_NS) + ", 0.05, 8, ";
  const auto capped = QueryRowsAsText(*session, head + "3.0)");
  REQUIRE((capped.size() == 8));
  REQUIRE((QueryRowsAsText(*session, head + "1e300)") == capped));

  for (const auto& rejected : {std::string("'inf'::DOUBLE"), std::string("'nan'::DOUBLE")}) {
    const auto error = ExecuteExpectError(*session, head + rejected + ")");
    REQUIRE((error.find("sample_fps must be finite and greater than zero") != std::string::npos));
  }
}
