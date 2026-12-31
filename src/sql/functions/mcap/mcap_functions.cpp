#include "hyleon/sql/functions/mcap_functions.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "hyleon/extension/named_arguments.hpp"
#include "hyleon/extension/scalar_function_factory.hpp"
#include "hyleon/sql/functions/mcap_blob.hpp"
#include "hyleon/sql/functions/mcap_channel_plan.hpp"
#include "hyleon/sql/functions/mcap_chunk_windows.hpp"
#include "hyleon/sql/functions/mcap_codec.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"
#include "hyleon/sql/functions/mcap_family_functions.hpp"
#include "hyleon/sql/functions/mcap_function_common.hpp"
#include "hyleon/sql/functions/mcap_h264.hpp"
#include "hyleon/sql/functions/mcap_image_fmp4.hpp"
#include "hyleon/sql/functions/mcap_pushdown.hpp"
#include "hyleon/sql/functions/mcap_records.hpp"
#include "hyleon/sql/functions/mcap_row_writer.hpp"
#include "hyleon/sql/functions/mcap_segment_sampler.hpp"
#include "hyleon/sql/functions/mcap_source.hpp"
#include "hyleon/sql/functions/mcap_time.hpp"
#include "hyleon/types/hyleon_types.hpp"

using namespace ::duckdb;
using namespace hyleon::extension;
using namespace hyleon::types;

namespace hyleon::sql {
namespace {

struct FamilyState : public LocalTableFunctionState {
  idx_t topic_index = 0;
  idx_t offset = 0;
};

unique_ptr<LocalTableFunctionState> InitFamily([[maybe_unused]] ExecutionContext& context,
                                               [[maybe_unused]] TableFunctionInitInput& input,
                                               [[maybe_unused]] GlobalTableFunctionState* state) {
  return make_uniq<FamilyState>();
}

struct SummarySource : public TableFunctionData {
  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }

  std::shared_ptr<const McapSummary> summary;
  std::vector<McapTopic> topics;
  unique_ptr<McapEpisode> episode;
};

void AppendTime(McapRowWriter& writer, const std::optional<uint64_t>& nanos) {
  if (!nanos.has_value()) {
    writer.AppendNull();
    return;
  }
  writer.Append(CheckedNs(*nanos));
}

std::string ChunkIndexWindow(const LanceObjectLocation& location, const McapChunkSummary& chunk) {
  if (chunk.message_index_offsets.empty() || chunk.message_index_length == 0) {
    return {};
  }
  uint64_t first = chunk.message_index_offsets.front().second;
  for (const auto& offset : chunk.message_index_offsets) {
    first = std::min(first, offset.second);
  }
  return ReadMcapObjectRange(location, first, chunk.message_index_length);
}

std::map<uint16_t, std::pair<uint64_t, uint64_t>> ChannelTimeRanges(
    const McapSummary& summary, const LanceObjectLocation& location) {
  std::map<uint16_t, std::pair<uint64_t, uint64_t>> ranges;
  std::map<const McapChunkSummary*, std::string> windows;
  for (const auto& chunk : summary.chunks) {
    for (const auto& offset : chunk.message_index_offsets) {
      const auto channel_id = offset.first;
      auto window = windows.find(&chunk);
      if (window == windows.end()) {
        window = windows.emplace(&chunk, ChunkIndexWindow(location, chunk)).first;
      }
      if (window->second.empty()) {
        continue;
      }
      const auto times = ReadMcapMessageIndex(window->second, channel_id);
      if (times.empty()) {
        continue;
      }
      const auto low = *std::min_element(times.begin(), times.end());
      const auto high = *std::max_element(times.begin(), times.end());
      const auto found = ranges.find(channel_id);
      if (found == ranges.end()) {
        ranges.emplace(channel_id, std::make_pair(low, high));
        continue;
      }
      found->second.first = std::min(found->second.first, low);
      found->second.second = std::max(found->second.second, high);
    }
  }
  return ranges;
}

std::vector<McapTopic> TopicsOf(const McapSummary& summary, const LanceObjectLocation& location) {
  std::vector<McapTopic> topics;
  const auto ranges = ChannelTimeRanges(summary, location);
  for (const auto& channel : summary.channels) {
    auto topic = TopicOf(channel);
    const auto range = ranges.find(channel.channel_id);
    if (range != ranges.end()) {
      topic.first_log_time_ns = range->second.first;
      topic.last_log_time_ns = range->second.second;
    }
    topics.push_back(std::move(topic));
  }
  return topics;
}

unique_ptr<FunctionData> BindSummary(ClientContext& context, TableFunctionBindInput& input,
                                     const char* function) {
  const auto location = ResolveEpisodeLocation(context, input, function, true);
  auto source = make_uniq<SummarySource>();
  source->summary = OpenEpisodeSummary(location);
  if (!McapChannelPlan::DeclaredChannels(*source->summary)) {
    source->episode = make_uniq<McapEpisode>(location, source->summary, McapFamily::All);
    return source;
  }
  source->topics = TopicsOf(*source->summary, location);
  return source;
}

unique_ptr<FunctionData> TopicsBind(ClientContext& context, TableFunctionBindInput& input,
                                    vector<duckdb::LogicalType>& return_types,
                                    vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::INTEGER, duckdb::LogicalType::INTEGER};
  names = {"topic",         "schema_name",       "message_encoding",
           "message_count", "first_log_time_ns", "last_log_time_ns",
           "channel_id",    "schema_id"};
  return BindSummary(context, input, "mcap_topics");
}

void TopicsExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                DataChunk& output) {
  const auto& source = input.bind_data->Cast<SummarySource>();
  auto& state = input.local_state->Cast<FamilyState>();
  const auto& topics = source.episode ? source.episode->Topics() : source.topics;
  McapRowWriter writer(output);
  idx_t count = 0;
  while (count < writer.RowCapacity() && state.offset < topics.size()) {
    const auto& topic = topics[state.offset];
    writer.SetRow(count);
    writer.Append(topic.topic);
    writer.Append(topic.schema_name);
    writer.Append(topic.message_encoding);
    writer.Append(static_cast<int64_t>(topic.message_count));
    AppendTime(writer, topic.first_log_time_ns);
    AppendTime(writer, topic.last_log_time_ns);
    writer.Append(static_cast<int32_t>(topic.channel_id));
    writer.Append(static_cast<int32_t>(topic.schema_id));
    state.offset++;
    count++;
  }
  writer.Finish(count);
}

unique_ptr<FunctionData> SummaryBind(ClientContext& context, TableFunctionBindInput& input,
                                     vector<duckdb::LogicalType>& return_types,
                                     vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::BIGINT, duckdb::LogicalType::BIGINT};
  names = {"mcap_profile", "mcap_library", "recording_start_time_ns", "recording_end_time_ns"};
  return BindSummary(context, input, "mcap_episode");
}

void SummaryExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                 DataChunk& output) {
  const auto& source = input.bind_data->Cast<SummarySource>();
  auto& state = input.local_state->Cast<FamilyState>();
  if (state.offset > 0) {
    output.SetChildCardinality(0);
    return;
  }
  const auto& profile = source.episode ? source.episode->Profile() : source.summary->profile;
  const auto& library = source.episode ? source.episode->Library() : source.summary->library;
  const auto start = source.episode ? source.episode->StartTimeNs() : source.summary->start_time_ns;
  const auto end = source.episode ? source.episode->EndTimeNs() : source.summary->end_time_ns;
  McapRowWriter writer(output);
  writer.SetRow(0);
  writer.Append(profile);
  writer.Append(library);
  writer.Append(CheckedNs(start));
  writer.Append(CheckedNs(end));
  writer.Finish(1);
  state.offset = 1;
}

struct TrackAggregate {
  std::string frame_id;
  int32_t width = 0;
  int32_t height = 0;
  uint64_t first_log_time_ns = 0;
  uint64_t last_log_time_ns = 0;
  uint64_t frames = 0;
};

struct TrackSource : public McapReaderSource<McapAccessUnitReader> {};

struct TrackRow {
  std::string topic;
  std::string frame_id;
  int32_t width = 0;
  int32_t height = 0;
  double nominal_fps = 0;
};

struct TrackState : public LocalTableFunctionState {
  std::vector<TrackRow> rows;
  bool built = false;
  idx_t offset = 0;
};

unique_ptr<FunctionData> TracksBind(ClientContext& context, TableFunctionBindInput& input,
                                    vector<duckdb::LogicalType>& return_types,
                                    vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::INTEGER, duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::DOUBLE};
  names = {"source_topic", "frame_id", "image_width", "image_height", "nominal_fps"};
  const auto location = ResolveEpisodeLocation(context, input, "mcap_video_tracks", true);
  auto source = make_uniq<TrackSource>();
  source->location = location;
  source->summary = OpenEpisodeSummary(location);
  return source;
}

unique_ptr<LocalTableFunctionState> InitTrackState(
    [[maybe_unused]] ExecutionContext& context, [[maybe_unused]] TableFunctionInitInput& input,
    [[maybe_unused]] GlobalTableFunctionState* state) {
  return make_uniq<TrackState>();
}

void TracksExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                DataChunk& output) {
  const auto& source = input.bind_data->Cast<TrackSource>();
  auto& state = input.local_state->Cast<TrackState>();
  source.EnsureReader(McapTimeWindow{});
  if (!state.built) {
    std::map<std::string, TrackAggregate> aggregates;
    std::vector<std::string> order;
    McapAccessUnit unit;
    bool have_unit = false;
    while (true) {
      {
        const std::lock_guard<std::mutex> guard(source.lock);
        have_unit = source.reader->Next(unit);
      }
      if (!have_unit) {
        break;
      }
      auto found = aggregates.find(unit.topic);
      if (found == aggregates.end()) {
        found = aggregates.emplace(unit.topic, TrackAggregate()).first;
        order.push_back(unit.topic);
      }
      auto& entry = found->second;
      if (entry.frame_id.empty() && !unit.frame_id.empty()) {
        entry.frame_id = std::string(unit.frame_id);
      }
      const auto scan = ScanH264(unit.data);
      if (entry.width == 0 && scan.width > 0) {
        entry.width = scan.width;
        entry.height = scan.height;
      }
      if (entry.frames == 0 || unit.log_time_ns < entry.first_log_time_ns) {
        entry.first_log_time_ns = unit.log_time_ns;
      }
      if (entry.frames == 0 || unit.log_time_ns > entry.last_log_time_ns) {
        entry.last_log_time_ns = unit.log_time_ns;
      }
      entry.frames++;
    }
    for (const auto& topic : order) {
      const auto& entry = aggregates.at(topic);
      TrackRow row;
      row.topic = topic;
      row.frame_id = entry.frame_id;
      row.width = entry.width;
      row.height = entry.height;
      row.nominal_fps = SpanFps(McapSpanCount{entry.frames}, McapSpanStart{entry.first_log_time_ns},
                                McapSpanEnd{entry.last_log_time_ns});
      state.rows.push_back(std::move(row));
    }
    state.built = true;
  }
  idx_t count = 0;
  McapRowWriter writer(output);
  while (count < writer.RowCapacity() && state.offset < state.rows.size()) {
    const auto& row = state.rows[state.offset++];
    writer.SetRow(count);
    writer.Append(row.topic);
    writer.Append(row.frame_id);
    writer.Append(row.width);
    writer.Append(row.height);
    writer.Append(row.nominal_fps);
    count++;
  }
  writer.Finish(count);
}

struct GopSource : public McapReaderSource<McapGopReader> {
  uint32_t gop_frames = 20;
};

unique_ptr<FunctionData> GopsBind(ClientContext& context, TableFunctionBindInput& input,
                                  vector<duckdb::LogicalType>& return_types,
                                  vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::BOOLEAN, duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BLOB};
  names = {"source_topic",         "gop_index",         "first_frame_index", "frame_count",
           "starts_with_keyframe", "gop_start_time_ns", "gop_end_time_ns",   "segment_bytes",
           "prefix_bytes",         "segment_data"};
  const auto location = ResolveEpisodeLocation(context, input, "mcap_video_gops", true);
  const auto gop_frames = GopFramesArgument(input, 20);
  auto source = make_uniq<GopSource>();
  source->location = location;
  source->summary = OpenEpisodeSummary(location);
  source->gop_frames = static_cast<uint32_t>(gop_frames);
  return source;
}

constexpr idx_t kGopRowsPerChunk = 8;

void GopsExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
              DataChunk& output) {
  const auto& source = input.bind_data->Cast<GopSource>();
  source.EnsureReader(source.gop_frames, Bounds(source.window), true);
  McapRowWriter writer(output);
  idx_t count = 0;
  while (count < kGopRowsPerChunk && count < writer.RowCapacity()) {
    McapVideoGop gop;
    bool have_gop = false;
    {
      const std::lock_guard<std::mutex> guard(source.lock);
      have_gop = source.reader->Next(gop);
    }
    if (!have_gop) {
      break;
    }
    writer.SetRow(count);
    writer.Append(gop.topic);
    writer.Append(static_cast<int32_t>(gop.gop_index));
    writer.Append(static_cast<int64_t>(gop.first_frame_index));
    writer.Append(static_cast<int32_t>(gop.frame_count));
    writer.Append(gop.starts_with_keyframe);
    writer.Append(CheckedNs(gop.start_log_time_ns));
    writer.Append(CheckedNs(gop.end_log_time_ns));
    writer.Append(static_cast<int64_t>(gop.segment.size()));
    writer.Append(static_cast<int64_t>(gop.prefix_bytes));
    writer.Append(gop.segment.data(), gop.segment.size());
    count++;
  }
  writer.Finish(count);
}

struct FrameSource : public McapReaderSource<McapGopReader> {
  uint32_t gop_frames = 20;
};

struct FrameState : public LocalTableFunctionState {
  McapVideoGop gop;
  bool has_gop = false;
  idx_t offset = 0;
};

unique_ptr<FunctionData> FramesBind(ClientContext& context, TableFunctionBindInput& input,
                                    vector<duckdb::LogicalType>& return_types,
                                    vector<Identifier>& names) {
  return_types = {
      duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,  duckdb::LogicalType::INTEGER,
      duckdb::LogicalType::INTEGER, duckdb::LogicalType::BOOLEAN, duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BLOB,
      duckdb::LogicalType::BLOB};
  names = {"source_topic",    "frame_index",      "gop_index",      "frame_index_in_gop",
           "is_keyframe",     "mcap_log_time_ns", "frame_time_ns",  "frame_bytes",
           "publish_time_ns", "sequence",         "segment_offset", "payload_prefix",
           "payload_suffix"};
  const auto location = ResolveEpisodeLocation(context, input, "mcap_video_frames", true);
  const auto gop_frames = GopFramesArgument(input, 20);
  auto source = make_uniq<FrameSource>();
  source->location = location;
  source->summary = OpenEpisodeSummary(location);
  source->gop_frames = static_cast<uint32_t>(gop_frames);
  return source;
}

unique_ptr<LocalTableFunctionState> InitFrameState(
    [[maybe_unused]] ExecutionContext& context, [[maybe_unused]] TableFunctionInitInput& input,
    [[maybe_unused]] GlobalTableFunctionState* state) {
  return make_uniq<FrameState>();
}

void FramesExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                DataChunk& output) {
  const auto& source = input.bind_data->Cast<FrameSource>();
  source.EnsureReader(source.gop_frames, McapTimeWindow{});
  auto& state = input.local_state->Cast<FrameState>();
  McapRowWriter writer(output);
  idx_t count = 0;
  const auto capacity = writer.RowCapacity();
  while (count < capacity) {
    if (!state.has_gop || state.offset >= state.gop.frames.size()) {
      bool have_gop = false;
      {
        const std::lock_guard<std::mutex> guard(source.lock);
        have_gop = source.reader->Next(state.gop);
      }
      if (!have_gop) {
        break;
      }
      state.has_gop = true;
      state.offset = 0;
      continue;
    }
    const auto& frame = state.gop.frames[state.offset++];
    writer.SetRow(count);
    writer.Append(state.gop.topic);
    writer.Append(static_cast<int64_t>(frame.frame_index));
    writer.Append(static_cast<int32_t>(state.gop.gop_index));
    writer.Append(static_cast<int32_t>(frame.frame_index_in_gop));
    writer.Append(frame.is_keyframe);
    writer.Append(CheckedNs(frame.log_time_ns));
    writer.Append(frame.source_timestamp_ns);
    writer.Append(static_cast<int64_t>(frame.size));
    writer.Append(CheckedNs(frame.publish_time_ns));
    writer.Append(static_cast<int64_t>(frame.sequence));
    writer.Append(static_cast<int64_t>(frame.offset));
    writer.Append(frame.payload_prefix.data(), frame.payload_prefix.size());
    writer.Append(frame.payload_suffix.data(), frame.payload_suffix.size());
    count++;
  }
  writer.Finish(count);
}

struct AccessUnitSource : public McapReaderSource<McapAccessUnitReader> {};

struct AccessUnitState : public LocalTableFunctionState {
  idx_t offset = 0;
};

unique_ptr<FunctionData> AccessUnitsBind(ClientContext& context, TableFunctionBindInput& input,
                                         vector<duckdb::LogicalType>& return_types,
                                         vector<Identifier>& names) {
  const auto location = ResolveEpisodeLocation(context, input, "mcap_access_units", true);
  auto source = make_uniq<AccessUnitSource>();
  source->location = location;
  source->summary = OpenEpisodeSummary(location);
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BOOLEAN, duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BLOB,    duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT};
  names = {"source_topic", "frame_index",     "is_keyframe", "log_time_ns",
           "data",         "publish_time_ns", "sequence"};
  return source;
}

unique_ptr<LocalTableFunctionState> AccessUnitsInit(
    [[maybe_unused]] ExecutionContext& context, [[maybe_unused]] TableFunctionInitInput& input,
    [[maybe_unused]] GlobalTableFunctionState* state) {
  return make_uniq<AccessUnitState>();
}

constexpr idx_t kAccessUnitRowsPerChunk = 8;

void AccessUnitsScan([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                     DataChunk& output) {
  const auto& source = input.bind_data->Cast<AccessUnitSource>();
  source.EnsureReader(McapTimeWindow{});
  McapRowWriter writer(output);
  idx_t count = 0;
  while (count < kAccessUnitRowsPerChunk && count < writer.RowCapacity()) {
    McapAccessUnit unit;
    bool have_unit = false;
    {
      const std::lock_guard<std::mutex> guard(source.lock);
      have_unit = source.reader->Next(unit);
    }
    if (!have_unit) {
      break;
    }
    writer.SetRow(count);
    writer.Append(unit.topic);
    writer.Append(static_cast<int64_t>(unit.frame_index));
    writer.Append(unit.is_keyframe);
    writer.Append(CheckedNs(unit.log_time_ns));
    writer.Append(unit.data.data(), unit.data.size());
    writer.Append(CheckedNs(unit.publish_time_ns));
    writer.Append(static_cast<int64_t>(unit.sequence));
    count++;
  }
  writer.Finish(count);
}

void EncodeCompressedVideoScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                                 Vector& result) {
  BinaryExecutor::Execute<string_t, string_t, string_t>(
      args.data[0], args.data[1], result, args.size(), [&](string_t format, string_t data) {
        const auto encoded =
            EncodeCompressedVideo({.format = std::string_view(format.GetData(), format.GetSize()),
                                   .data = std::string_view(data.GetData(), data.GetSize())});
        return StringVector::AddStringOrBlob(result, encoded);
      });
}

void EncodeCompressedVideoWithHeaderScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                                           Vector& result) {
  const std::span<string_t> entries(FlatVector::GetDataMutable<string_t>(result), args.size());
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    std::string frame_id;
    if (!hyleon::types::RowIsNull(args, 3, row)) {
      frame_id = hyleon::types::ReadString(args, 3, row);
    }
    const auto encoded =
        EncodeCompressedVideo({.format = hyleon::types::ReadString(args, 0, row),
                               .data = hyleon::types::ReadBlob(args, 1, row, "data")},
                              hyleon::types::ReadBigInt(args, 2, row), frame_id);
    entries[row] = StringVector::AddStringOrBlob(result, encoded);
  });
}

}

void RegisterMcapFunctions(ExtensionLoader& loader) {
  RegisterMcapSegmentFunctions(loader);
  RegisterMcapImageFmp4Functions(loader);
  RegisterMcapRecordFunctions(loader);
  RegisterMcapFamilyFunctions(loader);
  RegisterMcapBlobFunctions(loader);
  loader.RegisterFunction(TableFunction("mcap_topics", {duckdb::LogicalType::VARCHAR}, TopicsExec,
                                        TopicsBind, nullptr, InitFamily));
  loader.RegisterFunction(TableFunction("mcap_episode", {duckdb::LogicalType::VARCHAR}, SummaryExec,
                                        SummaryBind, nullptr, InitFamily));
  const TableFunction tracks("mcap_video_tracks",
                             {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER},
                             TracksExec, TracksBind, nullptr, InitTrackState);
  loader.RegisterFunction(tracks);
  TableFunction gops("mcap_video_gops",
                     {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER}, GopsExec,
                     GopsBind, nullptr, InitFamily);
  gops.pushdown_complex_filter = TimeWindowPushdown<GopSource, 5>;
  loader.RegisterFunction(gops);
  const TableFunction frames("mcap_video_frames",
                             {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER},
                             FramesExec, FramesBind, nullptr, InitFrameState);
  loader.RegisterFunction(frames);
  const TableFunction access_units("mcap_access_units", {duckdb::LogicalType::VARCHAR},
                                   AccessUnitsScan, AccessUnitsBind, nullptr, AccessUnitsInit);
  loader.RegisterFunction(access_units);
  loader.RegisterFunction(MakeScalarFunction(
      "encode_compressed_video", {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BLOB},
      duckdb::LogicalType::BLOB, EncodeCompressedVideoScalar));
  loader.RegisterFunction(
      MakeScalarFunction("encode_compressed_video",
                         {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BLOB,
                          duckdb::LogicalType::BIGINT, duckdb::LogicalType::VARCHAR},
                         duckdb::LogicalType::BLOB, EncodeCompressedVideoWithHeaderScalar));
}

}
