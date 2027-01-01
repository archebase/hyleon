#include "catch.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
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
using ::hyleon::testing::RequireContains;
using ::hyleon::testing::ScratchPath;

void RequireLerobotFrameRows(const std::vector<std::vector<std::string>>& frames) {
  REQUIRE((frames.size() == 3));
  REQUIRE((frames[0][0] == "0"));
  REQUIRE((frames[0][1] == "0"));
  REQUIRE((frames[0][2] == "0"));
  REQUIRE((frames[0][3] == "0"));
  REQUIRE((frames[0][4] == "0.0"));
  REQUIRE((frames[0][5] == "1.5"));
  REQUIRE((frames[2][1] == "2"));
  REQUIRE((frames[2][4] == "0.2"));
}

void RequireLerobotEpisodeRows(const std::vector<std::vector<std::string>>& episodes) {
  REQUIRE((episodes.size() == 1));
  REQUIRE((episodes[0][0] == "0"));
  REQUIRE((episodes[0][1] == "3"));
  REQUIRE((episodes[0][2] == "0"));
  REQUIRE((episodes[0][3] == "3"));
  REQUIRE((episodes[0][4] == "0"));
  REQUIRE((episodes[0][5] == "0"));
  REQUIRE((episodes[0][6].find("pick") != std::string::npos));
}

void RequireLerobotEpisodeStats(const std::vector<std::vector<std::string>>& episode_stats) {
  REQUIRE((episode_stats[0][0].find('3') != std::string::npos));
  REQUIRE((episode_stats[0][1] == "[3]"));
  REQUIRE((episode_stats[0][2] == "[3.5]"));
}

void RequireLerobotTaskRows(const std::vector<std::vector<std::string>>& tasks) {
  REQUIRE((tasks.size() == 1));
  REQUIRE((tasks[0][0] == "0"));
  REQUIRE((tasks[0][1] == "pick"));
}

void RequireLerobotPandasMetadata(const std::vector<std::vector<std::string>>& pandas_metadata) {
  REQUIRE((pandas_metadata[0][0] == "1"));
}

void RequireLerobotInfoFeatures(const std::string& info_path) {
  RequireContains(info_path, R"("codebase_version": "v3.0")");
  RequireContains(info_path, "\"fps\": 10");
  RequireContains(info_path, "\"total_frames\": 3");
  RequireContains(info_path, "\"total_episodes\": 1");
  RequireContains(info_path,
                  R"("data_path": "data/chunk-{chunk_index:03d}/file-{file_index:03d}.parquet")");
  RequireContains(info_path, R"("temperature": {"dtype": "float64", "shape": [1], "fps": 10})");
  RequireContains(info_path,
                  R"("observation.state": {"dtype": "float64", "shape": [2], "fps": 10})");
  RequireContains(info_path, R"("note": {"dtype": "string", "shape": [1], "fps": 10})");
  RequireContains(info_path, R"("frame_index": {"dtype": "int64")");
}

}

TEST_CASE("COPY FORMAT lerobot writes a v3.0 episode a dataset reader can open",
          "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_export_lerobot_episode");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES "
      "(1.5::DOUBLE, [1.0, 2.0]::DOUBLE[], 'a'::VARCHAR), "
      "(2.5::DOUBLE, [3.0, 4.0]::DOUBLE[], 'b'::VARCHAR), "
      "(3.5::DOUBLE, [5.0, 6.0]::DOUBLE[], 'c'::VARCHAR)) "
      "t(temperature, \"observation.state\", note)) TO '" +
      path + "' (FORMAT lerobot, FPS 10, TASK 'pick', ROBOT_TYPE 'test')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto data_path = path + "/data/chunk-000/file-000.parquet";
  const auto episodes_path = path + "/meta/episodes/chunk-000/file-000.parquet";
  const auto tasks_path = path + "/meta/tasks.parquet";
  REQUIRE(std::filesystem::exists(data_path));
  REQUIRE(std::filesystem::exists(episodes_path));
  REQUIRE(std::filesystem::exists(tasks_path));
  RequireLerobotInfoFeatures(path + "/meta/info.json");

  const auto frames = Rows(*session.Query(
      "SELECT episode_index, frame_index, \"index\", task_index, timestamp, temperature, "
      "\"observation.state\", note FROM parquet_scan('" +
      data_path + "') ORDER BY frame_index"));
  RequireLerobotFrameRows(frames);

  const auto episodes = Rows(*session.Query(
      "SELECT episode_index, length, dataset_from_index, dataset_to_index, \"data/chunk_index\", "
      "\"data/file_index\", tasks FROM parquet_scan('" +
      episodes_path + "')"));
  const auto episode_stats = Rows(
      *session.Query("SELECT \"stats/observation.state/mean\", \"stats/observation.state/count\", "
                     "\"stats/temperature/max\" FROM parquet_scan('" +
                     episodes_path + "')"));
  RequireLerobotEpisodeRows(episodes);
  RequireLerobotEpisodeStats(episode_stats);

  RequireContains(path + "/meta/stats.json", R"("observation.state": {"min": [1, 2])");
  RequireContains(path + "/meta/stats.json", "\"count\": [3]");
  const auto stats = ReadFile(path + "/meta/stats.json");
  REQUIRE((stats.find("\"note\"") == std::string::npos));

  const auto tasks =
      Rows(*session.Query("SELECT task_index, task FROM parquet_scan('" + tasks_path + "')"));
  const auto pandas_metadata = Rows(
      *session.Query("SELECT COUNT(*) FROM parquet_kv_metadata('" + tasks_path +
                     "') WHERE key = 'pandas' AND CAST(value AS VARCHAR) LIKE '%index_columns%'"));
  RequireLerobotTaskRows(tasks);
  RequireLerobotPandasMetadata(pandas_metadata);
}

TEST_CASE("an episode keeps the index and the offset it was given", "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_export_lerobot_index");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy =
      session.Query("COPY (SELECT * FROM (VALUES (1.0::DOUBLE), (2.0::DOUBLE)) t(value)) TO '" +
                    path + "' (FORMAT lerobot, EPISODE_INDEX 5, INDEX_OFFSET 10, FPS 2)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  const auto data_path = path + "/data/chunk-000/file-000.parquet";
  REQUIRE(std::filesystem::exists(data_path));
  const auto frames =
      Rows(*session.Query("SELECT episode_index, frame_index, \"index\" FROM parquet_scan('" +
                          data_path + "') ORDER BY frame_index"));
  REQUIRE((frames.size() == 2));
  REQUIRE((frames[0][0] == "5"));
  REQUIRE((frames[0][1] == "0"));
  REQUIRE((frames[0][2] == "10"));
  REQUIRE((frames[1][2] == "11"));
  const auto episodes = Rows(*session.Query(
      "SELECT episode_index, dataset_from_index, dataset_to_index FROM parquet_scan('" + path +
      "/meta/episodes/chunk-000/file-000.parquet')"));
  REQUIRE((episodes[0][0] == "5"));
  REQUIRE((episodes[0][1] == "10"));
  REQUIRE((episodes[0][2] == "12"));
  RequireContains(path + "/meta/info.json", R"("splits": {"train": "5:6"})");
}

TEST_CASE("a lerobot feature keeps the name the query selected", "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_export_lerobot_names");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      R"(COPY (SELECT 1.0::DOUBLE AS "slam_pose", 2.0::DOUBLE AS "observation.state") TO ')" +
      path + "' (FORMAT lerobot)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  const auto info = ReadFile(path + "/meta/info.json");
  REQUIRE((info.find("\"slam_pose\": {\"dtype\": \"float64\", \"shape\": [1], \"fps\": 30}") !=
           std::string::npos));
  REQUIRE(
      (info.find("\"observation.state\": {\"dtype\": \"float64\", \"shape\": [1], \"fps\": 30}") !=
       std::string::npos));
  REQUIRE((info.find("observation.slam_pose") == std::string::npos));
}

TEST_CASE("a lerobot episode keeps the quotes a task and a feature name carry",
          "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_export_lerobot_quoted");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      R"(COPY (SELECT * FROM (VALUES (1.0::DOUBLE, 2.0::DOUBLE)) t("a""b", n)) TO ')" + path +
      "' (FORMAT lerobot, FPS 2, TASK 'pick ''the'' cube')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  const auto tasks =
      Rows(*session.Query("SELECT task FROM parquet_scan('" + path + "/meta/tasks.parquet')"));
  REQUIRE((tasks.size() == 1));
  REQUIRE((tasks[0][0] == "pick 'the' cube"));
  const auto frames = Rows(*session.Query(R"(SELECT "a""b" FROM parquet_scan(')" + path +
                                          "/data/chunk-000/file-000.parquet')"));
  REQUIRE((frames.size() == 1));
  REQUIRE((frames[0][0] == "1.0"));
  const auto episodes = Rows(*session.Query(R"(SELECT "stats/a""b/max" FROM parquet_scan(')" +
                                            path + "/meta/episodes/chunk-000/file-000.parquet')"));
  REQUIRE((episodes.size() == 1));
  REQUIRE((episodes[0][0] == "[1.0]"));
}

TEST_CASE("a lerobot copy the writer refuses reports why", "[export_lerobot]") {
  struct Refusal {
    const char* name;
    const char* sql;
    std::vector<std::string> fragments;
  };
  const std::vector<Refusal> refusals = {
      {"a lerobot query with a bookkeeping column is refused",
       "COPY (SELECT 1 AS episode_index) TO '/tmp/hyleon_export_lerobot_refused' (FORMAT lerobot)",
       {"episode_index"}},
      {"a feature whose rows carry different list lengths is refused",
       "COPY (SELECT * FROM (VALUES ([1.0, 2.0]::DOUBLE[]), ([1.0, 2.0, 3.0]::DOUBLE[])) "
       "t(\"observation.state\")) TO '/tmp/hyleon_export_lerobot_ragged' (FORMAT lerobot)",
       {"one shape"}},
      {"a whole fps is required",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_lerobot_fps' (FORMAT lerobot, FPS "
       "29.97)",
       {"whole number"}},
      {"an episode index beyond the writer limit is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_lerobot_episode_index' (FORMAT "
       "lerobot, EPISODE_INDEX 9223372036854775807)",
       {"EPISODE_INDEX"}},
      {"a negative episode index is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_lerobot_episode_index_negative' "
       "(FORMAT lerobot, EPISODE_INDEX -1)",
       {"EPISODE_INDEX"}},
      {"an index offset beyond the writer limit is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_lerobot_index_offset' (FORMAT "
       "lerobot, INDEX_OFFSET 9223372036854775807)",
       {"INDEX_OFFSET"}},
      {"a negative index offset is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_lerobot_index_offset_negative' "
       "(FORMAT lerobot, INDEX_OFFSET -1)",
       {"INDEX_OFFSET"}},
      {"an fps beyond the writer limit is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_lerobot_fps_max' (FORMAT lerobot, "
       "FPS 1e300)",
       {"FPS"}},
  };
  for (const auto& refusal : refusals) {
    INFO(refusal.name);
    EngineFixture fixture;
    auto& session = fixture.Session();
    ExecuteExpectErrorContaining(session, refusal.sql, refusal.fragments);
  }
}

TEST_CASE("a lerobot v3.0 dataset the loader check reads", "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_lerobot_v3_loader_check");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES "
      "(7::BIGINT, [7.0, 0.7, 70.0]::DOUBLE[], [0.7, 7.0]::DOUBLE[], 0.7::DOUBLE, 'seven'), "
      "(3::BIGINT, [3.0, 0.3, 30.0]::DOUBLE[], [0.3, 3.0]::DOUBLE[], 0.3::DOUBLE, 'three'), "
      "(1::BIGINT, [1.0, 0.1, 10.0]::DOUBLE[], [0.1, 1.0]::DOUBLE[], 0.1::DOUBLE, 'one'), "
      "(8::BIGINT, [8.0, 0.8, 80.0]::DOUBLE[], [0.8, 8.0]::DOUBLE[], 0.8::DOUBLE, 'eight'), "
      "(2::BIGINT, [2.0, 0.2, 20.0]::DOUBLE[], [0.2, 2.0]::DOUBLE[], 0.2::DOUBLE, 'two'), "
      "(6::BIGINT, [6.0, 0.6, 60.0]::DOUBLE[], [0.6, 6.0]::DOUBLE[], 0.6::DOUBLE, 'six'), "
      "(4::BIGINT, [4.0, 0.4, 40.0]::DOUBLE[], [0.4, 4.0]::DOUBLE[], 0.4::DOUBLE, 'four'), "
      "(5::BIGINT, [5.0, 0.5, 50.0]::DOUBLE[], [0.5, 5.0]::DOUBLE[], 0.5::DOUBLE, 'five')) "
      "t(frame_seq, \"observation.state\", action, reward, note)) TO '" +
      path +
      "' (FORMAT lerobot, FPS 30, EPISODE_INDEX 0, TASK 'pick the cube', ROBOT_TYPE 'so101', "
      "ORDER_COLUMN 'frame_seq')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  REQUIRE(std::filesystem::exists(path + "/meta/info.json"));
  const auto frames =
      Rows(*session.Query("SELECT frame_index, \"observation.state\"[1] FROM parquet_scan('" +
                          path + "/data/chunk-000/file-000.parquet') ORDER BY frame_index"));
  REQUIRE((frames.size() == 8));
  REQUIRE((frames[0][1] == "1.0"));
  REQUIRE((frames[7][1] == "8.0"));
}

TEST_CASE("a copy refuses a lerobot option it does not know", "[export_lerobot]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "COPY (SELECT 1::BIGINT AS frame_index) TO '/tmp/hyleon_lerobot_copy_unknown_option' "
      "(FORMAT lerobot, EPISODE_INDX 0)",
      "Unrecognized option \"episode_indx\"");
}

TEST_CASE("a lerobot rerun into an existing episode leaves every file untouched",
          "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_export_lerobot_rerun");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto first =
      session.Query("COPY (SELECT * FROM (VALUES (1.0::DOUBLE), (2.0::DOUBLE)) t(value)) TO '" +
                    path + "' (FORMAT lerobot, FPS 10)");
  if (first->HasError()) {
    FAIL(first->GetError());
  }
  const std::vector<std::string> files = {
      "/data/chunk-000/file-000.parquet", "/meta/episodes/chunk-000/file-000.parquet",
      "/meta/tasks.parquet", "/meta/stats.json", "/meta/info.json"};
  std::vector<std::string> before;
  for (const auto& file : files) {
    before.push_back(ReadFile(std::string(path) + file));
  }

  const auto second = session.Query(
      "COPY (SELECT * FROM (VALUES (9.0::DOUBLE), (8.0::DOUBLE), (7.0::DOUBLE)) t(value)) TO '" +
      path + "' (FORMAT lerobot, FPS 10, EPISODE_INDEX 1)");
  REQUIRE((second->HasError()));
  REQUIRE((second->GetError().find("the path already exists") != std::string::npos));
  for (std::size_t index = 0; index < files.size(); index++) {
    INFO(files[index]);
    REQUIRE((ReadFile(std::string(path) + files[index]) == before[index]));
  }
}

TEST_CASE("a lerobot copy with ORDER_COLUMN writes frame i on row i", "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_lerobot_order_column_rows");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES (30::BIGINT, 3.0::DOUBLE), "
      "(10::BIGINT, 1.0::DOUBLE), (20::BIGINT, 2.0::DOUBLE)) t(step, reward)) TO '" +
      path + "' (FORMAT lerobot, FPS 30, ORDER_COLUMN 'step')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto rows = Rows(*session.Query(
      "SELECT file_row_number, frame_index, reward, \"index\" FROM parquet_scan('" + path +
      "/data/chunk-000/file-000.parquet', file_row_number=true) ORDER BY file_row_number"));
  REQUIRE((rows.size() == 3));
  for (size_t row = 0; row < rows.size(); row++) {
    INFO(row);
    REQUIRE((rows[row][0] == std::to_string(row)));
    REQUIRE((rows[row][1] == std::to_string(row)));
    REQUIRE((rows[row][2] == std::to_string(row + 1) + ".0"));
    REQUIRE((rows[row][3] == std::to_string(row)));
  }
}

TEST_CASE("a lerobot copy without ORDER_COLUMN numbers frames in sink order", "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_lerobot_sink_order_rows");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES (30::BIGINT, 3.0::DOUBLE), "
      "(10::BIGINT, 1.0::DOUBLE), (20::BIGINT, 2.0::DOUBLE)) t(step, reward)) TO '" +
      path + "' (FORMAT lerobot, FPS 30)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto rows = Rows(*session.Query(
      "SELECT file_row_number, frame_index, reward FROM parquet_scan('" + path +
      "/data/chunk-000/file-000.parquet', file_row_number=true) ORDER BY file_row_number"));
  REQUIRE((rows.size() == 3));
  for (size_t row = 0; row < rows.size(); row++) {
    INFO(row);
    REQUIRE((rows[row][0] == std::to_string(row)));
    REQUIRE((rows[row][1] == std::to_string(row)));
  }
  REQUIRE((rows[0][2] == "3.0"));
  REQUIRE((rows[1][2] == "1.0"));
  REQUIRE((rows[2][2] == "2.0"));
}

TEST_CASE("a lerobot copy whose ORDER_COLUMN names an unselected column is refused",
          "[export_lerobot]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "COPY (SELECT 1.0::DOUBLE AS reward) TO '/tmp/hyleon_lerobot_order_column_absent' "
      "(FORMAT lerobot, ORDER_COLUMN 'step')",
      "ORDER_COLUMN names the column step, which the COPY query does not select");
}

void RunLerobotNonFiniteCopy(duckdb::Connection& session, const std::string& path) {
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES (1.0::DOUBLE, [2.0, 'nan'::DOUBLE]::DOUBLE[]), "
      "('nan'::DOUBLE, [4.0, 2.0]::DOUBLE[]), (3.0::DOUBLE, [6.0, 'inf'::DOUBLE]::DOUBLE[])) "
      "t(reward, \"observation.state\")) TO '" +
      path + "' (FORMAT lerobot, FPS 10, TASK 'pick', ROBOT_TYPE 'test')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
}

void RequireLerobotNonFiniteFrames(duckdb::Connection& session, const std::string& path) {
  const auto frames =
      Rows(*session.Query("SELECT isnan(reward), reward FROM parquet_scan('" + path +
                          "/data/chunk-000/file-000.parquet') ORDER BY frame_index"));
  REQUIRE((frames.size() == 3));
  REQUIRE((frames[0][0] == "false"));
  REQUIRE((frames[0][1] == "1.0"));
  REQUIRE((frames[1][0] == "true"));
  REQUIRE((frames[2][1] == "3.0"));
}

void RequireLerobotNonFiniteStats(duckdb::Connection& session, const std::string& path) {
  const auto stats =
      Rows(*session.Query("SELECT \"stats/reward/min\"[1], \"stats/reward/max\"[1] IS NULL, "
                          "\"stats/reward/mean\"[1] IS NULL, \"stats/reward/std\"[1] IS NULL, "
                          "\"stats/observation.state/min\"[2], \"stats/observation.state/max\"[1], "
                          "\"stats/observation.state/max\"[2] IS NULL FROM parquet_scan('" +
                          path + "/meta/episodes/chunk-000/file-000.parquet')"));
  REQUIRE((stats.size() == 1));
  REQUIRE((stats[0][0] == "1.0"));
  REQUIRE((stats[0][1] == "true"));
  REQUIRE((stats[0][2] == "true"));
  REQUIRE((stats[0][3] == "true"));
  REQUIRE((stats[0][4] == "2.0"));
  REQUIRE((stats[0][5] == "6.0"));
  REQUIRE((stats[0][6] == "true"));
  RequireContains(
      path + "/meta/stats.json",
      R"("reward": {"min": [1], "max": [null], "mean": [null], "std": [null], "count": [3]})");
}

TEST_CASE("a lerobot copy over non-finite feature values writes NULL stats", "[export_lerobot]") {
  const ScratchPath path("/tmp/hyleon_export_lerobot_nonfinite_stats");
  EngineFixture fixture;
  auto& session = fixture.Session();
  RunLerobotNonFiniteCopy(session, path);
  RequireLerobotNonFiniteFrames(session, path);
  RequireLerobotNonFiniteStats(session, path);
}
