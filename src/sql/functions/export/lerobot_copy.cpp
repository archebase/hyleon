#include "hyleon/extension/copy_options.hpp"
#include "hyleon/sql/functions/export_copy.hpp"
#include "hyleon/sql/functions/export_query.hpp"

#include "hyleon/common/json/json_support.hpp"
#include "hyleon/storage/io/storage_path.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/sql/functions/export_registration.hpp"

using namespace ::duckdb;
using namespace hyleon::extension;
using namespace hyleon::storage;
using namespace ::hyleon::common;

namespace hyleon::sql {

namespace {

constexpr int64_t kLerobotChunksSize = 1000;
constexpr auto kMaxOptionValue = static_cast<int64_t>(std::numeric_limits<int32_t>::max());
constexpr int64_t kDataFilesSizeMb = 100;
constexpr int64_t kVideoFilesSizeMb = 200;

constexpr const char* kCodebaseVersion = "v3.0";
constexpr const char* kInfoPath = "meta/info.json";
constexpr const char* kStatsPath = "meta/stats.json";
constexpr const char* kTasksPath = "meta/tasks.parquet";
constexpr const char* kDataPathTemplate =
    "data/chunk-{chunk_index:03d}/file-{file_index:03d}.parquet";
constexpr const char* kVideoPathTemplate =
    "videos/{video_key}/chunk-{chunk_index:03d}/file-{file_index:03d}.mp4";
constexpr const char* kDataRelativePath = "data/chunk-000/file-000.parquet";
constexpr const char* kEpisodesRelativePath = "meta/episodes/chunk-000/file-000.parquet";

constexpr std::array<const char*, 5> kLerobotBookkeeping = {"episode_index", "frame_index",
                                                            "timestamp", "index", "task_index"};

constexpr const char* kTasksPandasMetadata =
    "{\"index_columns\": [\"task\"], \"column_indexes\": [{\"name\": null, "
    "\"field_name\": null, "
    "\"pandas_type\": \"unicode\", \"numpy_type\": \"object\", \"metadata\": "
    "{\"encoding\": "
    "\"UTF-8\"}}], \"columns\": [{\"name\": \"task_index\", \"field_name\": "
    "\"task_index\", "
    "\"pandas_type\": \"int64\", \"numpy_type\": \"int64\", \"metadata\": "
    "null}, {\"name\": "
    "\"task\", \"field_name\": \"task\", \"pandas_type\": \"unicode\", "
    "\"numpy_type\": \"object\", "
    "\"metadata\": null}], \"attributes\": {}, \"creator\": {\"library\": "
    "\"pyarrow\", "
    "\"version\": "
    "\"25.0.1\"}, \"pandas_version\": \"2.3.3\"}";

struct LerobotFeature {
  std::string name;
  std::string dtype;
  std::vector<int64_t> shape;
  bool numeric = true;
};

struct LerobotStats {
  std::vector<double> min;
  std::vector<double> max;
  std::vector<double> mean;
  std::vector<double> stddev;
  uint64_t count = 0;
};

struct LerobotBindData : public FunctionData {
  vector<Identifier> names;
  vector<LogicalType> types;
  duckdb::idx_t episode_index = 0;
  int64_t index_offset = 0;
  double fps = 30;
  std::string robot_type;
  std::string task;
  std::string split = "train";
  ExportRowOrder order_column;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    return make_uniq<LerobotBindData>(*this);
  }

  [[nodiscard]] bool Equals(const FunctionData& other) const override {
    const auto& that = other.Cast<LerobotBindData>();
    return names == that.names && types == that.types && episode_index == that.episode_index &&
           index_offset == that.index_offset && fps == that.fps && robot_type == that.robot_type &&
           task == that.task && split == that.split && order_column == that.order_column;
  }
};

struct LerobotGlobalState : public GlobalFunctionData {
  std::string path;
  ExportRowBuffer rows;
};

struct LerobotLocalState : public LocalFunctionData {};

bool IsBookkeepingName(const std::string& name) {
  return std::ranges::any_of(kLerobotBookkeeping,
                             [&name](const char* reserved) { return name == reserved; });
}

std::string FeatureJson(const std::string& name, const std::string& dtype,
                        const std::vector<int64_t>& shape, int64_t fps) {
  return JsonQuote(name) + ": " +
         JsonObjectElements({{"dtype", JsonQuote(dtype)},
                             {"shape", JsonShape(shape)},
                             {"fps", std::to_string(fps)}},
                            true);
}

LerobotStats StatsOf(const ExportAggregate& aggregate, duckdb::idx_t dimension) {
  LerobotStats stats;
  if (aggregate.scans == 0) {
    return stats;
  }
  stats.count = aggregate.count;
  for (duckdb::idx_t index = 0; index < dimension; index++) {
    const auto scan = std::min(index, aggregate.scans - 1);
    stats.mean.push_back(aggregate.means[scan]);
    stats.stddev.push_back(aggregate.stddevs[scan]);
    stats.min.push_back(aggregate.mins[scan]);
    stats.max.push_back(aggregate.maxes[scan]);
  }
  return stats;
}

LerobotStats BookkeepingStats(const std::string& name, const LerobotBindData& bind,
                              duckdb::idx_t count) {
  LerobotStats stats;
  stats.count = static_cast<uint64_t>(count);
  const auto frames = static_cast<double>(count);
  double minimum = 0;
  double maximum = 0;
  if (name == "episode_index") {
    minimum = static_cast<double>(bind.episode_index);
    maximum = minimum;
  } else if (name == "frame_index") {
    minimum = 0;
    maximum = frames - 1;
  } else if (name == "timestamp") {
    minimum = 0;
    maximum = (frames - 1) / bind.fps;
  } else if (name == "index") {
    minimum = static_cast<double>(bind.index_offset);
    maximum = minimum + frames - 1;
  }
  double stddev = 0;
  if (count >= 2 && (name == "frame_index" || name == "index" || name == "timestamp")) {
    const auto frame_stddev = std::sqrt((frames * frames - 1) / 12.0);
    stddev = name == "timestamp" ? frame_stddev / bind.fps : frame_stddev;
  }
  stats.min.push_back(minimum);
  stats.max.push_back(maximum);
  stats.mean.push_back((minimum + maximum) / 2);
  stats.stddev.push_back(stddev);
  return stats;
}

std::string StatsJson(const std::vector<LerobotFeature>& features,
                      const std::vector<LerobotStats>& stats) {
  std::string json = "{";
  bool first = true;
  for (duckdb::idx_t index = 0; index < features.size(); index++) {
    if (!features[index].numeric) {
      continue;
    }
    const auto& value = stats[index];
    json += JsonArrayElementPrefix(first, true);
    json += JsonQuote(features[index].name) + ": " +
            JsonObjectElements({{"min", JsonDoubleArray(value.min)},
                                {"max", JsonDoubleArray(value.max)},
                                {"mean", JsonDoubleArray(value.mean)},
                                {"std", JsonDoubleArray(value.stddev)},
                                {"count", JsonArrayElements({std::to_string(value.count)}, false)}},
                               true);
  }
  json += "}";
  return json;
}

std::string InfoJson(const LerobotBindData& bind, const std::vector<LerobotFeature>& features,
                     duckdb::idx_t rows) {
  const auto fps = static_cast<int64_t>(bind.fps);
  std::string features_json = "{";
  bool first_feature = true;
  for (const auto& feature : features) {
    features_json += JsonArrayElementPrefix(first_feature, true);
    features_json += FeatureJson(feature.name, feature.dtype, feature.shape, fps);
  }
  features_json += "}";
  return JsonObjectElements(
      {{"codebase_version", JsonQuote(kCodebaseVersion)},
       {"robot_type", JsonQuote(bind.robot_type)},
       {"total_episodes", "1"},
       {"total_frames", std::to_string(rows)},
       {"total_tasks", "1"},
       {"chunks_size", std::to_string(kLerobotChunksSize)},
       {"data_files_size_in_mb", std::to_string(kDataFilesSizeMb)},
       {"video_files_size_in_mb", std::to_string(kVideoFilesSizeMb)},
       {"fps", std::to_string(fps)},
       {"splits",
        JsonObjectElements({{bind.split, JsonQuote(std::to_string(bind.episode_index) + ":" +
                                                   std::to_string(bind.episode_index + 1))}},
                           true)},
       {"data_path", JsonQuote(kDataPathTemplate)},
       {"video_path", JsonQuote(kVideoPathTemplate)},
       {"features", features_json}},
      true);
}

std::string ParquetCopySql(const LerobotBindData& bind, const ExportRowBuffer& rows,
                           const std::string& data_path) {
  const std::string frame =
      "row_number() OVER (ORDER BY " + bind.order_column.Expression() + ") - 1";
  std::string numbered;
  for (duckdb::idx_t column = 0; column < bind.names.size(); column++) {
    numbered += rows.QuotedColumn(column) + ", ";
  }
  numbered += "CAST(" + std::to_string(bind.episode_index) + " AS BIGINT) AS \"episode_index\", ";
  numbered += "CAST(" + frame + " AS BIGINT) AS \"frame_index\"";

  std::string columns;
  for (duckdb::idx_t column = 0; column < bind.names.size(); column++) {
    columns += rows.QuotedColumn(column) + ", ";
  }
  columns += R"("episode_index", "frame_index", )";
  columns += "CAST(CAST(" + std::to_string(bind.index_offset) + " AS BIGINT) + ";
  columns += R"("frame_index" AS BIGINT) AS "index", )";
  columns += "CAST(CAST(\"frame_index\" AS DOUBLE) / " + JsonDouble(bind.fps) +
             R"( AS FLOAT) AS "timestamp", CAST(0 AS BIGINT) AS "task_index")";

  return "COPY (SELECT " + columns + " FROM (SELECT " + numbered + " FROM " + rows.QuotedTable() +
         R"( ORDER BY "frame_index")) TO )" + SQLString::ToString(data_path) +
         " (FORMAT parquet, COMPRESSION zstd)";
}

std::string StatsDoubleSql(double value) {
  if (!std::isfinite(value)) {
    return "CAST(NULL AS DOUBLE)";
  }
  return "CAST(" + JsonDouble(value) + " AS DOUBLE)";
}

std::string DoubleListSql(const std::vector<double>& values) {
  std::string sql = "list_value(";
  for (size_t index = 0; index < values.size(); index++) {
    if (index > 0) {
      sql += ", ";
    }
    sql += StatsDoubleSql(values[index]);
  }
  sql += ")";
  return sql;
}

std::string EpisodesCopySql(const LerobotBindData& bind, duckdb::idx_t rows,
                            const std::vector<LerobotFeature>& features,
                            const std::vector<LerobotStats>& stats, const std::string& path) {
  if (rows > static_cast<duckdb::idx_t>(std::numeric_limits<int64_t>::max() - bind.index_offset)) {
    throw InvalidInputException(
        "COPY FORMAT lerobot cannot place %llu rows at "
        "INDEX_OFFSET %lld: the frame index "
        "overflows",
        static_cast<uint64_t>(rows), bind.index_offset);
  }
  const auto dataset_to_index = bind.index_offset + static_cast<int64_t>(rows);
  std::string select;
  select += "CAST(" + std::to_string(bind.episode_index) + " AS BIGINT) AS \"episode_index\", ";
  select += "CAST(0 AS BIGINT) AS \"data/chunk_index\", ";
  select += "CAST(0 AS BIGINT) AS \"data/file_index\", ";
  select += "CAST(" + std::to_string(bind.index_offset) + " AS BIGINT) AS \"dataset_from_index\", ";
  select += "CAST(" + std::to_string(dataset_to_index) + " AS BIGINT) AS \"dataset_to_index\", ";
  select += "CAST(0 AS BIGINT) AS \"meta/episodes/chunk_index\", ";
  select += "CAST(0 AS BIGINT) AS \"meta/episodes/file_index\", ";
  select += "list_value(" + SQLString::ToString(bind.task) + ") AS \"tasks\", ";
  select += "CAST(" + std::to_string(rows) + " AS BIGINT) AS \"length\"";
  for (duckdb::idx_t index = 0; index < features.size(); index++) {
    if (!features[index].numeric) {
      continue;
    }
    const auto& value = stats[index];
    const auto prefix = "stats/" + features[index].name + "/";
    select +=
        ", " + DoubleListSql(value.min) + " AS " + SQLQuotedIdentifier::ToString(prefix + "min");
    select +=
        ", " + DoubleListSql(value.max) + " AS " + SQLQuotedIdentifier::ToString(prefix + "max");
    select +=
        ", " + DoubleListSql(value.mean) + " AS " + SQLQuotedIdentifier::ToString(prefix + "mean");
    select +=
        ", " + DoubleListSql(value.stddev) + " AS " + SQLQuotedIdentifier::ToString(prefix + "std");
    select += ", list_value(CAST(" + std::to_string(value.count) + " AS BIGINT)) AS " +
              SQLQuotedIdentifier::ToString(prefix + "count");
  }
  return "COPY (SELECT " + select + " FROM (VALUES (1)) t(dummy)) TO " + SQLString::ToString(path) +
         " (FORMAT parquet, COMPRESSION zstd)";
}

std::string TasksCopySql(const LerobotBindData& bind, const std::string& path) {
  return "COPY (SELECT CAST(0 AS BIGINT) AS \"task_index\", CAST(" +
         SQLString::ToString(bind.task) + " AS VARCHAR) AS \"task\") TO " +
         SQLString::ToString(path) + " (FORMAT parquet, COMPRESSION zstd, KV_METADATA {pandas: " +
         SQLString::ToString(kTasksPandasMetadata) + "})";
}

const CopyOptionTable& kLerobotCopyOptions() {
  static const CopyOptionTable table = {
      {"episode_index", LogicalType::BIGINT}, {"fps", LogicalType::DOUBLE},
      {"index_offset", LogicalType::BIGINT},  {"robot_type", LogicalType::VARCHAR},
      {"task", LogicalType::VARCHAR},         {"split", LogicalType::VARCHAR},
  };
  return table;
}

void LerobotCopyOptions([[maybe_unused]] ClientContext& context, CopyOptionsInput& input) {
  kLerobotCopyOptions().Register(input);
  ExportRowOrder::Register(input);
}

unique_ptr<FunctionData> LerobotBind([[maybe_unused]] ClientContext& context,
                                     CopyFunctionBindInput& input, const vector<Identifier>& names,
                                     const vector<LogicalType>& types) {
  if (names.empty()) {
    throw InvalidInputException(
        "COPY FORMAT lerobot needs a query with at "
        "least one column: its columns describe the "
        "features of the dataset");
  }
  auto bind = make_uniq<LerobotBindData>();
  for (duckdb::idx_t column = 0; column < names.size(); column++) {
    const auto& name = names[column].GetIdentifierName();
    if (IsBookkeepingName(name)) {
      throw InvalidInputException(
          "COPY FORMAT lerobot writes the %s column "
          "itself; select it out of the query",
          name);
    }
    const auto& value_type = ValueType(types[column]);
    if (LeRobotDType(value_type).empty()) {
      throw InvalidInputException(
          "COPY FORMAT lerobot cannot write column %s: "
          "the type %s has no LeRobot feature",
          name, value_type.ToString());
    }
    if (IsListType(types[column]) && value_type.id() == LogicalTypeId::VARCHAR) {
      throw InvalidInputException(
          "COPY FORMAT lerobot cannot write column %s: "
          "a vector of strings has no LeRobot feature",
          name);
    }
  }
  const auto episode_index =
      BoundedIntegerOption(input.info, "episode_index", 0, 0, kMaxOptionValue);
  bind->episode_index = static_cast<duckdb::idx_t>(episode_index);
  bind->fps = BoundedDoubleOption(input.info, "fps", 30, 1, static_cast<double>(kMaxOptionValue));
  if (bind->fps != std::floor(bind->fps)) {
    throw InvalidInputException("FPS must be a positive whole number");
  }
  bind->index_offset = BoundedIntegerOption(input.info, "index_offset", 0, 0, kMaxOptionValue);
  bind->robot_type = StringOption(input.info, "robot_type", "");
  bind->task = StringOption(input.info, "task", "");
  bind->split = StringOption(input.info, "split", "train");
  if (bind->split.empty()) {
    throw InvalidInputException("SPLIT must name the split the episode belongs to");
  }
  bind->order_column = ExportRowOrder::Bind(input.info, names);
  bind->names = names;
  bind->types = types;
  return bind;
}

unique_ptr<GlobalFunctionData> LerobotInitGlobal(ClientContext& context, FunctionData& data,
                                                 const string& file_path) {
  auto& bind = data.Cast<LerobotBindData>();
  if (file_path.empty()) {
    throw InvalidInputException("COPY FORMAT lerobot needs a dataset directory as its target");
  }
  RefuseEngineDirectoryOutput(file_path, "lerobot");
  auto state = make_uniq<LerobotGlobalState>();
  state->path = file_path;
  state->rows.Open(context, bind.names, bind.types);
  return state;
}

unique_ptr<LocalFunctionData> LerobotInitLocal([[maybe_unused]] ExecutionContext& context,
                                               [[maybe_unused]] FunctionData& data) {
  return make_uniq<LerobotLocalState>();
}

void LerobotSink([[maybe_unused]] ExecutionContext& context, [[maybe_unused]] FunctionData& data,
                 GlobalFunctionData& global, [[maybe_unused]] LocalFunctionData& local,
                 DataChunk& input) {
  global.Cast<LerobotGlobalState>().rows.Append(input);
}

void LerobotCombine([[maybe_unused]] ExecutionContext& context, [[maybe_unused]] FunctionData& data,
                    [[maybe_unused]] GlobalFunctionData& global,
                    [[maybe_unused]] LocalFunctionData& local) {}

void LerobotFinalize(ClientContext& context, FunctionData& data, GlobalFunctionData& global) {
  auto& bind = data.Cast<LerobotBindData>();
  auto& state = global.Cast<LerobotGlobalState>();
  state.rows.Finish();
  const auto rows = state.rows.RowCount();
  if (rows == 0) {
    throw InvalidInputException("COPY FORMAT lerobot needs at least one row to write an episode");
  }

  const auto profile = ProfileExport(state.rows, bind.types);
  std::vector<LerobotFeature> features;
  std::vector<LerobotStats> stats;
  features.reserve(bind.names.size() + 5);
  stats.reserve(bind.names.size() + 5);
  for (duckdb::idx_t column = 0; column < bind.names.size(); column++) {
    LerobotFeature feature;
    feature.name = bind.names[column].GetIdentifierName();
    const auto& value_type = ValueType(bind.types[column]);
    feature.dtype = LeRobotDType(value_type);
    feature.numeric = value_type.id() != LogicalTypeId::VARCHAR;
    duckdb::idx_t dimension = 1;
    if (IsListType(bind.types[column])) {
      dimension = ListLengthOf(profile[column], feature.name, "lerobot");
      feature.shape = {static_cast<int64_t>(dimension)};
    } else {
      feature.shape = {1};
    }
    auto feature_stats = LerobotStats();
    if (feature.numeric) {
      if (!profile[column].elements.empty()) {
        LerobotStats collected;
        collected.count = profile[column].rows;
        for (const auto& element : profile[column].elements) {
          collected.mean.push_back(element.means.empty() ? 0.0 : element.means[0]);
          collected.stddev.push_back(element.stddevs.empty() ? 0.0 : element.stddevs[0]);
          collected.min.push_back(element.mins.empty() ? 0.0 : element.mins[0]);
          collected.max.push_back(element.maxes.empty() ? 0.0 : element.maxes[0]);
        }
        feature_stats = std::move(collected);
      } else {
        feature_stats = StatsOf(profile[column].value, dimension);
        feature_stats.count = profile[column].rows;
      }
    }
    stats.push_back(std::move(feature_stats));
    features.push_back(std::move(feature));
  }
  const std::vector<std::pair<std::string, std::string>> bookkeeping = {{"episode_index", "int64"},
                                                                        {"frame_index", "int64"},
                                                                        {"timestamp", "float32"},
                                                                        {"index", "int64"},
                                                                        {"task_index", "int64"}};
  for (const auto& feature : bookkeeping) {
    LerobotFeature declared;
    declared.name = feature.first;
    declared.dtype = feature.second;
    declared.shape = {1};
    stats.push_back(BookkeepingStats(feature.first, bind, rows));
    features.push_back(std::move(declared));
  }

  auto& fs = FileSystem::GetFileSystem(context);
  const auto data_path = JoinStoragePath(state.path, kDataRelativePath);
  const auto episodes_path = JoinStoragePath(state.path, kEpisodesRelativePath);
  const auto tasks_path = JoinStoragePath(state.path, kTasksPath);
  const auto stats_path = JoinStoragePath(state.path, kStatsPath);
  const auto info_path = JoinStoragePath(state.path, kInfoPath);
  for (const auto& path : {data_path, episodes_path, tasks_path, stats_path, info_path}) {
    if (fs.FileExists(path)) {
      throw IOException("the export cannot write %s: the path already exists", path);
    }
  }
  EnsureDirectory(fs, JoinStoragePath(state.path, "data/chunk-000"));
  EnsureDirectory(fs, JoinStoragePath(state.path, "meta/episodes/chunk-000"));

  const std::vector<std::string> statements = {
      ParquetCopySql(bind, state.rows, data_path),
      EpisodesCopySql(bind, rows, features, stats, episodes_path), TasksCopySql(bind, tasks_path)};
  for (const auto& statement : statements) {
    QueryOrThrow(state.rows.GetConnection(), statement,
                 "COPY FORMAT lerobot could not write a metadata file");
  }

  WriteTextFile(fs, stats_path, StatsJson(features, stats));
  WriteTextFile(fs, info_path, InfoJson(bind, features, rows));
}

}  // namespace

void RegisterLerobotCopy(ExtensionLoader& loader) {
  CopyFunction copy("lerobot");
  copy.copy_options = LerobotCopyOptions;
  copy.copy_to_bind = LerobotBind;
  copy.copy_to_initialize_global = LerobotInitGlobal;
  copy.copy_to_initialize_local = LerobotInitLocal;
  copy.copy_to_sink = LerobotSink;
  copy.copy_to_combine = LerobotCombine;
  copy.copy_to_finalize = LerobotFinalize;
  loader.RegisterFunction(copy);
}

}  // namespace hyleon::sql
