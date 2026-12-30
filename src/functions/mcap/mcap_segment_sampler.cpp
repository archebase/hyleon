#include "duckdb/hyleon/functions/mcap/mcap_segment_sampler.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/common/text/ascii_case.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::mcap {

namespace {

struct RequiredColumn {
  const char* name;
  const char* source;
};

constexpr std::array<RequiredColumn, 7> kRequiredColumns = {{
    {"episode_id", "mcap_video_frame or mcap_topic"},
    {"channel_id", "mcap_video_frame or mcap_topic"},
    {"frame_index", "mcap_video_frame"},
    {"gop_index", "mcap_video_frame"},
    {"frame_index_in_gop", "mcap_video_frame"},
    {"log_time_ns", "mcap_video_frame"},
    {"nominal_fps", "mcap_topic"},
}};
constexpr idx_t kRequiredColumnCount = kRequiredColumns.size();

enum class InputColumn : uint8_t {
  EpisodeId = 0,
  ChannelId,
  FrameIndex,
  GopIndex,
  FrameIndexInGop,
  LogTimeNs,
  NominalFps,
};

constexpr idx_t ColumnIndex(InputColumn column) {
  return static_cast<idx_t>(column);
}

struct SegmentFramesBindData : public TableFunctionData {
  vector<column_t> columns;
  string episode_id;
  int32_t channel_id = 0;
  int64_t start_ns = 0;
  int64_t end_ns = 0;
  double trim_ratio = 0;
  int64_t max_frames = 0;
  double sample_fps = 0;
};

struct SegmentFrame {
  int64_t frame_index = 0;
  int32_t gop_index = 0;
  int32_t frame_index_in_gop = 0;
  int64_t log_time_ns = 0;
};

struct SegmentFramesGlobalState : public GlobalTableFunctionState {
  vector<SegmentFrame> window;
  double nominal_fps = 0;
  bool has_nominal_fps = false;
  vector<SegmentFrame> picks;
  idx_t next_pick = 0;
  bool picks_computed = false;

  [[nodiscard]] idx_t MaxThreads() const override {
    return 1;
  }
};

constexpr const char* kSegmentFrames = "segment_frames";

void BindInputColumns(const TableFunctionBindInput& input, SegmentFramesBindData& bind_data) {
  const auto required_columns = std::span(kRequiredColumns);
  bind_data.columns.assign(kRequiredColumnCount, DConstants::INVALID_INDEX);
  for (idx_t required = 0; required < kRequiredColumnCount; required++) {
    for (idx_t column = 0; column < input.input_table_names.size(); column++) {
      if (::hyleon::common::text::EqualFold(input.input_table_names[column].GetIdentifierName(),
                                            required_columns[required].name)) {
        bind_data.columns[required] = column;
        break;
      }
    }
    if (bind_data.columns[required] == DConstants::INVALID_INDEX) {
      throw InvalidInputException(
          "segment_frames: the frames input is missing column '%s', which the sampler reads "
          "from %s; pass (SELECT f.*, t.nominal_fps FROM mcap_video_frame f JOIN mcap_topic t "
          "USING (episode_id, channel_id))",
          required_columns[required].name, required_columns[required].source);
    }
  }
}

unique_ptr<FunctionData> SegmentFramesBind([[maybe_unused]] ClientContext& context,
                                           TableFunctionBindInput& input,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  auto bind_data = make_uniq<SegmentFramesBindData>();
  bind_data->episode_id = RequiredArgumentCastString(input, 1, kSegmentFrames, "episode_id");
  bind_data->channel_id = RequiredArgumentInt(input, 2, kSegmentFrames, "channel_id");
  bind_data->start_ns = RequiredArgumentBigInt(input, 3, kSegmentFrames, "start_ns");
  bind_data->end_ns = RequiredArgumentBigInt(input, 4, kSegmentFrames, "end_ns");
  bind_data->trim_ratio = RequiredArgumentDouble(input, 5, kSegmentFrames, "trim_ratio");
  bind_data->max_frames = RequiredArgumentInt(input, 6, kSegmentFrames, "max_frames");
  bind_data->sample_fps = RequiredArgumentDouble(input, 7, kSegmentFrames, "sample_fps");

  if (!(bind_data->trim_ratio >= 0) || bind_data->trim_ratio >= 0.5) {
    throw InvalidInputException(
        "segment_frames: trim_ratio must be at least 0 and less than 0.5, got %f",
        bind_data->trim_ratio);
  }
  if (bind_data->max_frames < 1) {
    throw InvalidInputException("segment_frames: max_frames must be at least 1, got %lld",
                                bind_data->max_frames);
  }
  if (!std::isfinite(bind_data->sample_fps) || !(bind_data->sample_fps > 0)) {
    throw InvalidInputException(
        "segment_frames: sample_fps must be finite and greater than zero, got %f",
        bind_data->sample_fps);
  }

  BindInputColumns(input, *bind_data);

  return_types.push_back(LogicalType::BIGINT);
  names.emplace_back("ord");
  return_types.push_back(LogicalType::BIGINT);
  names.emplace_back("frame_index");
  return_types.push_back(LogicalType::INTEGER);
  names.emplace_back("gop_index");
  return_types.push_back(LogicalType::INTEGER);
  names.emplace_back("frame_index_in_gop");
  return_types.push_back(LogicalType::BIGINT);
  names.emplace_back("log_time_ns");
  return bind_data;
}

unique_ptr<GlobalTableFunctionState> SegmentFramesInitGlobal(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<SegmentFramesGlobalState>();
}

OperatorResultType SegmentFramesInOut([[maybe_unused]] ExecutionContext& context,
                                      TableFunctionInput& data, DataChunk& input,
                                      DataChunk& output) {
  const auto& bind_data = data.bind_data->Cast<SegmentFramesBindData>();
  auto& state = data.global_state->Cast<SegmentFramesGlobalState>();
  const auto episode_column = bind_data.columns[ColumnIndex(InputColumn::EpisodeId)];
  const auto channel_column = bind_data.columns[ColumnIndex(InputColumn::ChannelId)];
  const auto frame_index_column = bind_data.columns[ColumnIndex(InputColumn::FrameIndex)];
  const auto gop_index_column = bind_data.columns[ColumnIndex(InputColumn::GopIndex)];
  const auto frame_in_gop_column = bind_data.columns[ColumnIndex(InputColumn::FrameIndexInGop)];
  const auto log_time_column = bind_data.columns[ColumnIndex(InputColumn::LogTimeNs)];
  const auto fps_column = bind_data.columns[ColumnIndex(InputColumn::NominalFps)];

  const duckdb::hyleon::types::StringColumnReader episode_reader(input.data[episode_column]);
  const duckdb::hyleon::types::IntegerColumnReader channel_reader(input.data[channel_column]);
  const duckdb::hyleon::types::BigIntColumnReader frame_index_reader(
      input.data[frame_index_column]);
  const duckdb::hyleon::types::IntegerColumnReader gop_index_reader(input.data[gop_index_column]);
  const duckdb::hyleon::types::IntegerColumnReader frame_in_gop_reader(
      input.data[frame_in_gop_column]);
  const duckdb::hyleon::types::BigIntColumnReader log_time_reader(input.data[log_time_column]);
  const duckdb::hyleon::types::DoubleColumnReader fps_reader(input.data[fps_column]);

  for (idx_t row = 0; row < input.size(); row++) {
    if (episode_reader.IsNull(row) || episode_reader.Get(row) != bind_data.episode_id) {
      continue;
    }
    if (channel_reader.IsNull(row) || channel_reader.Get(row) != bind_data.channel_id) {
      continue;
    }
    if (log_time_reader.IsNull(row)) {
      continue;
    }
    const auto log_time_ns = log_time_reader.Get(row);
    if (log_time_ns < bind_data.start_ns || log_time_ns >= bind_data.end_ns) {
      continue;
    }
    if (frame_index_reader.IsNull(row) || gop_index_reader.IsNull(row) ||
        frame_in_gop_reader.IsNull(row)) {
      continue;
    }
    if (!state.has_nominal_fps) {
      if (fps_reader.IsNull(row)) {
        throw InvalidInputException(
            "segment_frames: nominal_fps of the sampled channel must not be NULL");
      }
      state.nominal_fps = fps_reader.Get(row);
      state.has_nominal_fps = true;
    }
    state.window.push_back({frame_index_reader.Get(row), gop_index_reader.Get(row),
                            frame_in_gop_reader.Get(row), log_time_ns});
  }

  output.SetChildCardinality(0);
  return OperatorResultType::NEED_MORE_INPUT;
}

void ComputePicks(SegmentFramesGlobalState& state, const SegmentFramesBindData& bind_data) {
  if (state.window.empty()) {
    return;
  }
  std::sort(state.window.begin(), state.window.end(),
            [](const SegmentFrame& left, const SegmentFrame& right) {
              return left.frame_index < right.frame_index;
            });
  const auto row_count = static_cast<int64_t>(state.window.size());
  const int64_t last = row_count - 1;
  const int64_t trim =
      last >= 8
          ? static_cast<int64_t>(std::llround(static_cast<double>(last) * bind_data.trim_ratio))
          : 0;
  const int64_t start = trim;
  const int64_t end = last - trim;
  const int64_t total = end - start + 1;

  if (!std::isfinite(state.nominal_fps) || !(state.nominal_fps > 0)) {
    throw InvalidInputException(
        "segment_frames: nominal_fps of the sampled channel must be finite and greater than zero, "
        "got %f",
        state.nominal_fps);
  }
  const auto rounded_within = [total](double value) -> int64_t {
    if (!(value < static_cast<double>(total))) {
      return total;
    }
    if (value <= 0) {
      return 0;
    }
    return static_cast<int64_t>(std::llround(value));
  };
  const auto ideal =
      rounded_within(static_cast<double>(total) / state.nominal_fps * bind_data.sample_fps);
  const int64_t count = std::max<int64_t>(1, std::min({total, bind_data.max_frames, ideal}));
  const int64_t anchor_span = std::max<int64_t>(
      1, std::min<int64_t>(rounded_within(std::max(state.nominal_fps, 1.0) * 0.15),
                           std::llround(static_cast<double>(total) * 0.12)));

  vector<int64_t> indices;
  if (count <= 1) {
    indices.push_back(start + total / 2);
  } else if (count >= 4) {
    indices.push_back(start);
    indices.push_back(std::min(end, start + anchor_span));
    indices.push_back(std::max(start, end - anchor_span));
    indices.push_back(end);
    for (int64_t step = 1; step <= count - 4; step++) {
      const auto offset =
          static_cast<double>((end - start) * step) / static_cast<double>(count - 3);
      indices.push_back(static_cast<int64_t>(std::llround(static_cast<double>(start) + offset)));
    }
  } else {
    for (int64_t pick = 0; pick < count; pick++) {
      const auto offset = static_cast<double>((total - 1) * pick) / static_cast<double>(count - 1);
      indices.push_back(static_cast<int64_t>(std::llround(static_cast<double>(start) + offset)));
    }
  }
  std::sort(indices.begin(), indices.end());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  state.picks.reserve(indices.size());
  for (auto index : indices) {
    state.picks.push_back(state.window[static_cast<idx_t>(index)]);
  }
}

OperatorFinalizeResultType SegmentFramesFinal([[maybe_unused]] ExecutionContext& context,
                                              TableFunctionInput& data, DataChunk& output) {
  const auto& bind_data = data.bind_data->Cast<SegmentFramesBindData>();
  auto& state = data.global_state->Cast<SegmentFramesGlobalState>();
  if (!state.picks_computed) {
    ComputePicks(state, bind_data);
    state.picks_computed = true;
  }
  idx_t count = 0;
  while (state.next_pick < state.picks.size() && count < STANDARD_VECTOR_SIZE) {
    const auto& pick = state.picks[state.next_pick];
    output.data[0].Append(Value::BIGINT(static_cast<int64_t>(state.next_pick)));
    output.data[1].Append(Value::BIGINT(pick.frame_index));
    output.data[2].Append(Value::INTEGER(pick.gop_index));
    output.data[3].Append(Value::INTEGER(pick.frame_index_in_gop));
    output.data[4].Append(Value::BIGINT(pick.log_time_ns));
    state.next_pick++;
    count++;
  }
  output.SetChildCardinality(count);
  return state.next_pick < state.picks.size() ? OperatorFinalizeResultType::HAVE_MORE_OUTPUT
                                              : OperatorFinalizeResultType::FINISHED;
}

}

void RegisterMcapSegmentFunctions(ExtensionLoader& loader) {
  TableFunction sampler(
      "segment_frames",
      {LogicalType::TABLE, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::BIGINT,
       LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::INTEGER, LogicalType::DOUBLE},
      nullptr, SegmentFramesBind, SegmentFramesInitGlobal);
  sampler.in_out_function = SegmentFramesInOut;
  sampler.in_out_function_final = SegmentFramesFinal;
  sampler.projection_pushdown = false;
  sampler.parallelism = TableFunctionParallelism::FORCE_SINGLE_THREADED;
  loader.RegisterFunction(sampler);
}

}
