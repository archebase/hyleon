#include "hyleon/sql/functions/mcap_image_fmp4.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "hyleon/extension/named_arguments.hpp"
#include "hyleon/extension/value_row_emitter.hpp"
#include "hyleon/media/ffmpeg_guard.hpp"
#include "hyleon/sql/functions/fmp4_encode.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"
#include "hyleon/sql/functions/mcap_family_reader.hpp"
#include "hyleon/sql/functions/mcap_function_common.hpp"
#include "hyleon/sql/functions/mcap_h264.hpp"
#include "hyleon/sql/functions/mcap_time.hpp"
#include "hyleon/sql/functions/video_decode.hpp"
#include "hyleon/types/hyleon_types.hpp"

using namespace ::duckdb;
using namespace hyleon::extension;
using namespace hyleon::sql;
using namespace hyleon::media;
using namespace hyleon::types;

namespace hyleon::sql {
namespace {

enum class ImageFmp4Role : uint8_t { Init, Gops, Frames };

const char* ImageFmp4FunctionName(ImageFmp4Role role) {
  switch (role) {
    case ImageFmp4Role::Init:
      return "mcap_images_fmp4_init";
    case ImageFmp4Role::Gops:
      return "mcap_images_fmp4_gops";
    default:
      return "mcap_images_fmp4_frames";
  }
}

struct ImageFmp4BindData : TableFunctionData {
  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }

  unique_ptr<McapEpisode> episode;
  LanceObjectLocation location;
  std::shared_ptr<const McapSummary> summary;
  bool video = false;
  idx_t video_topic_count = 0;
  idx_t gop_frames = 5;
  Fmp4EncodeOptions encode;
  ImageFmp4Role role = ImageFmp4Role::Gops;
};

struct DecodedFrame {
  EncodeImage image;
  uint64_t log_time_ns = 0;
};

struct RunTimeRange {
  uint64_t start_ns = 0;
  uint64_t end_ns = 0;
};

struct VideoTopicBuffer {
  std::deque<DecodedFrame> pending;
  idx_t image_index = 0;
  idx_t gop_index = 0;
  int32_t width = 0;
  int32_t height = 0;
  double fps_hint = 0;
  bool init_done = false;
};

struct ImageFmp4GlobalState : GlobalTableFunctionState {
  idx_t topic_index = 0;
  idx_t sample_index = 0;
  idx_t gop_index = 0;
  unique_ptr<McapGopReader> video_reader;
  std::map<std::string, VideoTopicBuffer> buffers;
  std::deque<vector<Value>> pending;
  bool video_done = false;
};

struct PixelLayout {
  idx_t channels = 0;
  bool swap_red_blue = false;
};

bool LayoutOf(const std::string& encoding, PixelLayout& layout) {
  if (encoding == "rgb8" || encoding == "8UC3") {
    layout = PixelLayout{3, false};
    return true;
  }
  if (encoding == "bgr8") {
    layout = PixelLayout{3, true};
    return true;
  }
  if (encoding == "mono8" || encoding == "gray8" || encoding == "8UC1") {
    layout = PixelLayout{1, false};
    return true;
  }
  return false;
}

std::string ImageRowWhat(const std::string& topic, const McapImageSample& sample) {
  return "mcap_images_fmp4: topic \"" + topic + "\" carries a " + std::to_string(sample.width) +
         "x" + std::to_string(sample.height) + " image";
}

ImageRowGeometry CheckedRows(const std::string& topic, const McapImageSample& sample,
                             const PixelLayout& layout) {
  if (sample.width == 0 || sample.height == 0) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" carries a %ux%u image, which has no pixels to encode",
        topic, sample.width, sample.height);
  }
  uint64_t row_bytes = 0;
  try {
    row_bytes = hyleon::media::CheckedFrameBytes(sample.width, 1, layout.channels,
                                                 "mcap_images_fmp4: a row");
  } catch (const InvalidInputException&) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" carries a %ux%u image needing %llu bytes per row, which "
        "overflows the addressable size",
        topic, sample.width, sample.height,
        static_cast<uint64_t>(sample.width) * static_cast<uint64_t>(layout.channels));
  }
  const std::string what = ImageRowWhat(topic, sample);
  const uint64_t step = sample.step == 0 ? row_bytes : static_cast<uint64_t>(sample.step);
  RequireImageRowsFitPayload(sample.data.size(), step * sample.height, what);
  RequireImageRowStepCovers(step, row_bytes, what);
  RequireImageStepFits32Bits(step, what);
  return ImageRows(static_cast<int32_t>(sample.width), static_cast<int32_t>(sample.height),
                   static_cast<int32_t>(step), layout.channels, sample.data.size(), what);
}

void PackImage(const McapImageSample& sample, const ImageRowGeometry& rows,
               const PixelLayout& layout, int64_t pts_us, EncodeImage& image) {
  image.width = sample.width;
  image.height = sample.height;
  image.encoding = layout.channels == 3 ? "rgb8" : "gray8";
  image.pts_us = pts_us;
  image.data.resize(rows.PackedBytes());
  const std::span<const char> source_bytes(sample.data.data(), sample.data.size());
  const std::span<char> target_bytes(image.data.data(), image.data.size());
  for (size_t row = 0; row < sample.height; row++) {
    const auto source = source_bytes.subspan(row * rows.step, rows.row_bytes);
    const auto target = target_bytes.subspan(row * rows.row_bytes, rows.row_bytes);
    if (!layout.swap_red_blue) {
      std::copy(source.begin(), source.end(), target.begin());
      continue;
    }
    for (size_t column = 0; column < sample.width; column++) {
      target[column * 3] = source[column * 3 + 2];
      target[column * 3 + 1] = source[column * 3 + 1];
      target[column * 3 + 2] = source[column * 3];
    }
  }
}

struct SampleRun {
  const McapImageSample* samples = nullptr;
  idx_t count = 0;
};

int64_t CheckedDeltaNs(const string& topic, uint64_t origin_ns, uint64_t sample_ns,
                       idx_t sample_index) {
  int64_t delta = 0;
  try {
    delta = SignedDeltaNs(origin_ns, sample_ns);
  } catch (const InvalidInputException&) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" sample %llu carries log_time_ns %llu, which with the "
        "%llu ns presentation time its group starts at is a span wider than a BIGINT holds",
        topic, sample_index, sample_ns, origin_ns);
  }
  if (delta < 0) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" sample %llu carries log_time_ns %llu, earlier than the "
        "%llu ns presentation time its group starts at",
        topic, sample_index, sample_ns, origin_ns);
  }
  return delta;
}

void CheckTimeRange(const string& topic, uint64_t start_ns, uint64_t end_ns, idx_t first_index) {
  if (end_ns < start_ns) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" group starting at sample %llu ends at log_time_ns %llu, "
        "earlier than its start %llu",
        topic, first_index, end_ns, start_ns);
  }
}

vector<EncodeImage> RunImages(const string& topic, const SampleRun& run, uint64_t origin_ns,
                              idx_t base_index) {
  const std::span<const McapImageSample> samples(run.samples, static_cast<size_t>(run.count));
  const auto count = samples.size();
  PixelLayout layout;
  if (count == 0) {
    return {};
  }
  if (!LayoutOf(samples[0].encoding, layout)) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" carries %s images, which H.264 cannot encode: it takes "
        "8-bit rgb8, bgr8 or mono8",
        topic, samples[0].encoding);
  }
  vector<EncodeImage> images;
  images.reserve(count);
  for (idx_t index = 0; index < count; index++) {
    EncodeImage image;
    const auto rows = CheckedRows(topic, samples[index], layout);
    const auto pts_us = CheckedNs(static_cast<uint64_t>(CheckedDeltaNs(
                            topic, origin_ns, samples[index].log_time_ns, base_index + index))) /
                        1000;
    PackImage(samples[index], rows, layout, pts_us, image);
    images.emplace_back(std::move(image));
  }
  return images;
}

const std::vector<McapImageSample>& SamplesOf(const McapTrack<McapImageSample>& track) {
  return track.samples;
}

Fmp4EncodeOptions WithTopicFps(const Fmp4EncodeOptions& encode,
                               const std::vector<McapImageSample>& samples) {
  if (encode.fps > 0) {
    return encode;
  }
  const auto fps =
      SpanFps(McapSpanCount{samples.size()}, McapSpanStart{samples.front().log_time_ns},
              McapSpanEnd{samples.back().log_time_ns});
  if (fps <= 0) {
    return encode;
  }
  Fmp4EncodeOptions derived = encode;
  derived.fps = fps;
  return derived;
}

bool EmitInitRow(ImageFmp4GlobalState& state, const std::vector<McapTrack<McapImageSample>>& tracks,
                 idx_t gop_frames, const Fmp4EncodeOptions& encode, vector<Value>& row) {
  while (state.topic_index < tracks.size()) {
    const auto& track = tracks[state.topic_index++];
    const auto& samples = SamplesOf(track);
    if (samples.empty()) {
      continue;
    }
    const auto count = std::min<idx_t>(gop_frames, samples.size());
    const auto images =
        RunImages(track.topic.topic, {samples.data(), count}, samples[0].log_time_ns, 0);
    const auto segment = EncodeImagesAsFmp4(images, WithTopicFps(encode, samples));
    row = {Value(track.topic.topic),
           Value::INTEGER(static_cast<int32_t>(segment.width)),
           Value::INTEGER(static_cast<int32_t>(segment.height)),
           Value(images[0].encoding),
           Value::BIGINT(static_cast<int64_t>(segment.init.size())),
           BlobOf(segment.init)};
    return true;
  }
  return false;
}

bool EmitGopRow(ImageFmp4GlobalState& state, const std::vector<McapTrack<McapImageSample>>& tracks,
                idx_t gop_frames, const Fmp4EncodeOptions& encode, vector<Value>& row) {
  while (state.topic_index < tracks.size()) {
    const auto& track = tracks[state.topic_index];
    const auto& samples = SamplesOf(track);
    if (state.sample_index >= samples.size()) {
      state.topic_index++;
      state.sample_index = 0;
      state.gop_index = 0;
      continue;
    }
    const auto count = std::min<idx_t>(gop_frames, samples.size() - state.sample_index);
    const auto first = std::span<const McapImageSample>(samples).subspan(state.sample_index, count);
    CheckTimeRange(track.topic.topic, first[0].log_time_ns, first[count - 1].log_time_ns,
                   state.sample_index);
    const auto images = RunImages(track.topic.topic, {first.data(), count}, samples[0].log_time_ns,
                                  state.sample_index);
    const auto segment = EncodeImagesAsFmp4(images, WithTopicFps(encode, samples));
    row = {Value(track.topic.topic),
           Value::INTEGER(static_cast<int32_t>(state.gop_index)),
           Value::BIGINT(static_cast<int64_t>(state.sample_index)),
           Value::INTEGER(static_cast<int32_t>(segment.frames)),
           Value::INTEGER(static_cast<int32_t>(segment.width)),
           Value::INTEGER(static_cast<int32_t>(segment.height)),
           Value(images[0].encoding),
           TimeOf(first[0].log_time_ns),
           TimeOf(first[count - 1].log_time_ns),
           Value::BIGINT(static_cast<int64_t>(segment.fragment.size())),
           BlobOf(segment.fragment)};
    state.sample_index += count;
    state.gop_index++;
    return true;
  }
  return false;
}

bool EmitFrameRow(ImageFmp4GlobalState& state,
                  const std::vector<McapTrack<McapImageSample>>& tracks, idx_t gop_frames,
                  vector<Value>& row) {
  while (state.topic_index < tracks.size()) {
    const auto& track = tracks[state.topic_index];
    const auto& samples = SamplesOf(track);
    if (state.sample_index >= samples.size()) {
      state.topic_index++;
      state.sample_index = 0;
      state.gop_index = 0;
      continue;
    }
    const auto& sample = samples[state.sample_index];
    row = {Value(track.topic.topic),
           Value::BIGINT(static_cast<int64_t>(state.sample_index)),
           Value::INTEGER(static_cast<int32_t>(state.gop_index)),
           Value::INTEGER(static_cast<int32_t>(state.sample_index % gop_frames)),
           TimeOf(sample.log_time_ns),
           Value::INTEGER(CheckedInt32(sample.width, "an image width", track.topic.topic)),
           Value::INTEGER(CheckedInt32(sample.height, "an image height", track.topic.topic))};
    state.sample_index++;
    if (state.sample_index % gop_frames == 0) {
      state.gop_index++;
    }
    return true;
  }
  return false;
}

void TrackDimensions(const McapVideoGop& gop, VideoTopicBuffer& buffer) {
  if (buffer.width != 0 && buffer.height != 0) {
    return;
  }
  const auto scan = ScanH264(gop.segment);
  buffer.width = scan.width;
  buffer.height = scan.height;
}

void DecodeSourceGop(const McapVideoGop& gop, VideoTopicBuffer& buffer) {
  TrackDimensions(gop, buffer);
  const auto decoded = DecodeH264AllFrames(gop.segment, "rgb8");
  if (decoded.size() != gop.frames.size()) {
    throw InvalidInputException(
        "mcap_images_fmp4: topic \"%s\" group %llu decoded %llu frames from %llu access units; "
        "the source stream is not a one-access-unit-per-frame H.264 stream this re-encode can map",
        gop.topic, gop.gop_index, decoded.size(), gop.frames.size());
  }
  if (buffer.fps_hint <= 0) {
    const auto fps =
        SpanFps(McapSpanCount{gop.frames.size()}, McapSpanStart{gop.frames.front().log_time_ns},
                McapSpanEnd{gop.frames.back().log_time_ns});
    if (fps > 0) {
      buffer.fps_hint = fps;
    }
  }
  for (idx_t index = 0; index < decoded.size(); index++) {
    DecodedFrame frame;
    frame.log_time_ns = gop.frames[index].log_time_ns;
    frame.image.width = static_cast<uint32_t>(buffer.width);
    frame.image.height = static_cast<uint32_t>(buffer.height);
    frame.image.encoding = "rgb8";
    frame.image.data = decoded[index].data;
    if (frame.image.data.size() !=
        hyleon::media::CheckedFrameBytes(frame.image.width, frame.image.height, 3,
                                         "mcap_images_fmp4: a decoded frame")) {
      throw InvalidInputException(
          "mcap_images_fmp4: topic \"%s\" decoded a %llu byte frame, expected %llux%llu rgb8",
          gop.topic, frame.image.data.size(), frame.image.width, frame.image.height);
    }
    buffer.pending.push_back(std::move(frame));
  }
}

Fmp4Segment EncodePendingRun(const ImageFmp4BindData& bind, const string& topic,
                             VideoTopicBuffer& buffer, idx_t count, RunTimeRange& range) {
  const auto origin_ns = buffer.pending.front().log_time_ns;
  range.start_ns = origin_ns;
  range.end_ns = buffer.pending[count - 1].log_time_ns;
  vector<EncodeImage> images;
  images.reserve(count);
  for (idx_t index = 0; index < count; index++) {
    auto& frame = buffer.pending[index];
    frame.image.pts_us = CheckedNs(static_cast<uint64_t>(CheckedDeltaNs(
                             topic, origin_ns, frame.log_time_ns, buffer.image_index + index))) /
                         1000;
    images.push_back(std::move(frame.image));
  }
  Fmp4EncodeOptions encode = bind.encode;
  if (encode.fps <= 0) {
    encode.fps = buffer.fps_hint;
  }
  const auto segment = EncodeImagesAsFmp4(images, encode);
  for (idx_t index = 0; index < count; index++) {
    buffer.pending.pop_front();
  }
  buffer.image_index += count;
  buffer.gop_index++;
  return segment;
}

bool EmitVideoGopRow(const ImageFmp4BindData& bind, const string& topic, VideoTopicBuffer& buffer,
                     idx_t count, ImageFmp4GlobalState& state) {
  RunTimeRange range;
  const auto segment = EncodePendingRun(bind, topic, buffer, count, range);
  CheckTimeRange(topic, range.start_ns, range.end_ns, buffer.image_index - count);
  state.pending.push_back({Value(topic), Value::INTEGER(static_cast<int32_t>(buffer.gop_index - 1)),
                           Value::BIGINT(static_cast<int64_t>(buffer.image_index - count)),
                           Value::INTEGER(static_cast<int32_t>(count)),
                           Value::INTEGER(buffer.width), Value::INTEGER(buffer.height),
                           Value(std::string("rgb8")), TimeOf(range.start_ns), TimeOf(range.end_ns),
                           Value::BIGINT(static_cast<int64_t>(segment.fragment.size())),
                           BlobOf(segment.fragment)});
  return true;
}

bool EmitVideoInitRow(const ImageFmp4BindData& bind, const string& topic, VideoTopicBuffer& buffer,
                      idx_t count, ImageFmp4GlobalState& state) {
  RunTimeRange range;
  const auto segment = EncodePendingRun(bind, topic, buffer, count, range);
  state.pending.push_back(
      {Value(topic), Value::INTEGER(static_cast<int32_t>(segment.width)),
       Value::INTEGER(static_cast<int32_t>(segment.height)), Value(std::string("rgb8")),
       Value::BIGINT(static_cast<int64_t>(segment.init.size())), BlobOf(segment.init)});
  buffer.pending.clear();
  buffer.init_done = true;
  return true;
}

void EmitVideoFrameRows([[maybe_unused]] const ImageFmp4BindData& bind, const string& topic,
                        VideoTopicBuffer& buffer, const McapVideoGop& gop,
                        ImageFmp4GlobalState& state) {
  TrackDimensions(gop, buffer);
  for (const auto& frame : gop.frames) {
    const auto image_index = buffer.image_index++;
    state.pending.push_back({Value(topic), Value::BIGINT(static_cast<int64_t>(image_index)),
                             Value::INTEGER(static_cast<int32_t>(gop.gop_index)),
                             Value::INTEGER(static_cast<int32_t>(frame.frame_index_in_gop)),
                             TimeOf(frame.log_time_ns), Value::INTEGER(buffer.width),
                             Value::INTEGER(buffer.height)});
  }
}

struct VideoRowEmit {
  string topic;
  ImageFmp4Role role;
  idx_t count;
};

std::optional<VideoRowEmit> ReadyVideoBuffer(const ImageFmp4BindData& bind,
                                             ImageFmp4GlobalState& state) {
  for (auto& entry : state.buffers) {
    auto& buffer = entry.second;
    const idx_t count = buffer.pending.size();
    if (count == 0) {
      continue;
    }
    if (bind.role == ImageFmp4Role::Init && buffer.init_done) {
      continue;
    }
    return VideoRowEmit{entry.first, bind.role, count};
  }
  return std::nullopt;
}

std::optional<VideoRowEmit> ReadyVideoRows(const ImageFmp4BindData& bind,
                                           ImageFmp4GlobalState& state) {
  if (bind.role == ImageFmp4Role::Frames) {
    return std::nullopt;
  }
  return ReadyVideoBuffer(bind, state);
}

bool EmitVideoRows(const ImageFmp4BindData& bind, ImageFmp4GlobalState& state,
                   const VideoRowEmit& emit) {
  auto& buffer = state.buffers[emit.topic];
  if (emit.role == ImageFmp4Role::Init) {
    return EmitVideoInitRow(bind, emit.topic, buffer, emit.count, state);
  }
  return EmitVideoGopRow(bind, emit.topic, buffer, emit.count, state);
}

bool FillDrainedVideoRows(const ImageFmp4BindData& bind, ImageFmp4GlobalState& state) {
  if (bind.role == ImageFmp4Role::Frames) {
    return !state.pending.empty();
  }
  for (auto& entry : state.buffers) {
    auto& buffer = entry.second;
    if (buffer.pending.empty() || (bind.role == ImageFmp4Role::Init && buffer.init_done)) {
      continue;
    }
    const auto emit = VideoRowEmit{entry.first, bind.role, buffer.pending.size()};
    return EmitVideoRows(bind, state, emit);
  }
  return false;
}

bool FillVideoRows(const ImageFmp4BindData& bind, ImageFmp4GlobalState& state) {
  while (true) {
    if (const auto emit = ReadyVideoRows(bind, state)) {
      return EmitVideoRows(bind, state, *emit);
    }
    if (state.video_done) {
      return FillDrainedVideoRows(bind, state);
    }
    McapVideoGop gop;
    if (!state.video_reader->Next(gop)) {
      state.video_done = true;
      continue;
    }
    auto& buffer = state.buffers[gop.topic];
    if (bind.role == ImageFmp4Role::Frames) {
      EmitVideoFrameRows(bind, gop.topic, buffer, gop, state);
      if (!state.pending.empty()) {
        return true;
      }
      continue;
    }
    if (bind.role == ImageFmp4Role::Init && buffer.init_done) {
      continue;
    }
    DecodeSourceGop(gop, buffer);
  }
}

bool IsVideoEpisode(const McapSummary& summary, idx_t& video_topic_count) {
  video_topic_count = 0;
  for (const auto& channel : summary.channels) {
    auto topic = TopicOf(channel);
    if (FamilyWants(McapFamily::Images, topic)) {
      return false;
    }
    if (FamilyWants(McapFamily::Video, topic)) {
      video_topic_count++;
    }
  }
  return video_topic_count > 0;
}

bool ReadFmp4Int(const TableFunctionBindInput& input, const char* name, int64_t minimum,
                 int64_t maximum, int64_t& out) {
  const auto value = OptionalNamedArgument<int64_t>(input, name, duckdb::LogicalType::BIGINT);
  if (!value) {
    return false;
  }
  out = *value;
  if (out < minimum || out > maximum) {
    throw InvalidInputException("mcap_images_fmp4: %s must be between %lld and %lld, %lld given",
                                name, minimum, maximum, out);
  }
  return true;
}

void ReadFmp4Options(const TableFunctionBindInput& input, Fmp4EncodeOptions& out) {
  static const vector<string> kPresets = {"ultrafast", "superfast", "veryfast", "faster",
                                          "fast",      "medium",    "slow",     "slower",
                                          "veryslow",  "placebo"};
  const auto preset = StringArgument(input, "preset", {});
  if (!preset.empty()) {
    if (std::find(kPresets.begin(), kPresets.end(), preset) == kPresets.end()) {
      throw InvalidInputException(
          "mcap_images_fmp4: preset \"%s\" is not one of ultrafast, superfast, veryfast, "
          "faster, fast, medium, slow, slower, veryslow, placebo",
          preset);
    }
    out.preset = preset;
  }
  int64_t value = 0;
  if (ReadFmp4Int(input, "crf", 0, 51, value)) {
    out.crf = static_cast<int32_t>(value);
  }
  if (ReadFmp4Int(input, "bitrate_kbps", 0, 1000000, value)) {
    out.bitrate_kbps = static_cast<uint32_t>(value);
  }
  if (ReadFmp4Int(input, "threads", 0, 256, value)) {
    out.threads = static_cast<int32_t>(value);
  }
  if (ReadFmp4Int(input, "keyint_min", 0, 1000000, value)) {
    out.keyint_min = static_cast<int32_t>(value);
  }
  if (const auto scenecut =
          OptionalNamedArgument<bool>(input, "scenecut", duckdb::LogicalType::BOOLEAN)) {
    out.scenecut = *scenecut;
  }
  if (const auto fps_value =
          OptionalNamedArgument<double>(input, "fps", duckdb::LogicalType::DOUBLE)) {
    const auto fps = *fps_value;
    if (!std::isfinite(fps) || fps < 0 || fps > 1000) {
      throw InvalidInputException(
          "mcap_images_fmp4: fps must be between 0 and 1000, %f given (0 derives it from the "
          "presentation times)",
          fps);
    }
    out.fps = fps;
  }
}

unique_ptr<FunctionData> BindImageFmp4(ClientContext& context, TableFunctionBindInput& input,
                                       vector<duckdb::LogicalType>& return_types,
                                       vector<Identifier>& names, ImageFmp4Role role) {
  auto bind = make_uniq<ImageFmp4BindData>();
  bind->role = role;
  bind->location = ResolveEpisodeLocation(context, input, "mcap_images_fmp4", false);
  bind->summary = OpenEpisodeSummary(bind->location);
  bind->video = IsVideoEpisode(*bind->summary, bind->video_topic_count);
  if (!bind->video) {
    bind->episode = make_uniq<McapEpisode>(bind->location, bind->summary, McapFamily::Images);
  }
  bind->gop_frames = static_cast<idx_t>(GopFramesArgument(input, 5));
  ReadFmp4Options(input, bind->encode);
  switch (role) {
    case ImageFmp4Role::Init:
      return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER,
                      duckdb::LogicalType::INTEGER, duckdb::LogicalType::VARCHAR,
                      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BLOB};
      names = {"source_topic", "width", "height", "pixel_format", "init_bytes", "init_segment"};
      break;
    case ImageFmp4Role::Gops:
      return_types = {
          duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER, duckdb::LogicalType::BIGINT,
          duckdb::LogicalType::INTEGER, duckdb::LogicalType::INTEGER, duckdb::LogicalType::INTEGER,
          duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,
          duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BLOB};
      names = {"source_topic",    "gop_index",      "first_image_index", "image_count",
               "width",           "height",         "pixel_format",      "gop_start_time_ns",
               "gop_end_time_ns", "fragment_bytes", "fragment"};
      break;
    default:
      return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,
                      duckdb::LogicalType::INTEGER, duckdb::LogicalType::INTEGER,
                      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::INTEGER,
                      duckdb::LogicalType::INTEGER};
      names = {"source_topic", "image_index", "gop_index", "index_in_gop",
               "log_time_ns",  "width",       "height"};
      break;
  }
  return bind;
}

unique_ptr<FunctionData> InitBind(ClientContext& context, TableFunctionBindInput& input,
                                  vector<duckdb::LogicalType>& return_types,
                                  vector<Identifier>& names) {
  return BindImageFmp4(context, input, return_types, names, ImageFmp4Role::Init);
}

unique_ptr<FunctionData> GopsBind(ClientContext& context, TableFunctionBindInput& input,
                                  vector<duckdb::LogicalType>& return_types,
                                  vector<Identifier>& names) {
  return BindImageFmp4(context, input, return_types, names, ImageFmp4Role::Gops);
}

unique_ptr<FunctionData> FramesBind(ClientContext& context, TableFunctionBindInput& input,
                                    vector<duckdb::LogicalType>& return_types,
                                    vector<Identifier>& names) {
  return BindImageFmp4(context, input, return_types, names, ImageFmp4Role::Frames);
}

unique_ptr<GlobalTableFunctionState> InitGlobalState(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<ImageFmp4GlobalState>();
}

void ImageFmp4Scan([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                   DataChunk& output) {
  const auto& bind = input.bind_data->Cast<ImageFmp4BindData>();
  auto& state = input.global_state->Cast<ImageFmp4GlobalState>();
  idx_t produced = 0;
  while (produced < STANDARD_VECTOR_SIZE) {
    vector<Value> row;
    bool has_row = false;
    if (bind.video) {
      if (state.pending.empty()) {
        if (state.video_reader == nullptr) {
          state.video_reader = make_uniq<McapGopReader>(bind.location, bind.summary,
                                                        static_cast<uint32_t>(bind.gop_frames));
        }
        if (!FillVideoRows(bind, state)) {
          break;
        }
      }
      row = std::move(state.pending.front());
      state.pending.pop_front();
      has_row = true;
    } else {
      const auto& tracks = bind.episode->ImageTracks();
      switch (bind.role) {
        case ImageFmp4Role::Init:
          has_row = EmitInitRow(state, tracks, bind.gop_frames, bind.encode, row);
          break;
        case ImageFmp4Role::Gops:
          has_row = EmitGopRow(state, tracks, bind.gop_frames, bind.encode, row);
          break;
        default:
          has_row = EmitFrameRow(state, tracks, bind.gop_frames, row);
          break;
      }
    }
    if (!has_row) {
      break;
    }
    hyleon::extension::SetRowValues(output, produced, row, ImageFmp4FunctionName(bind.role));
    produced++;
  }
  output.SetChildCardinality(produced);
}

void RegisterOne(ExtensionLoader& loader, const char* name, table_function_bind_t bind,
                 const vector<duckdb::LogicalType>& arguments) {
  FunctionSignature signature;
  for (const auto& argument : arguments) {
    signature.AddParameter(argument);
  }
  signature.AddKeywordOnly(Identifier("preset"), duckdb::LogicalType::VARCHAR, Value("veryfast"));
  signature.AddKeywordOnly(Identifier("crf"), duckdb::LogicalType::INTEGER, Value::INTEGER(23));
  signature.AddKeywordOnly(Identifier("bitrate_kbps"), duckdb::LogicalType::INTEGER,
                           Value::INTEGER(0));
  signature.AddKeywordOnly(Identifier("threads"), duckdb::LogicalType::INTEGER, Value::INTEGER(0));
  signature.AddKeywordOnly(Identifier("keyint_min"), duckdb::LogicalType::INTEGER,
                           Value::INTEGER(0));
  signature.AddKeywordOnly(Identifier("scenecut"), duckdb::LogicalType::BOOLEAN,
                           Value::BOOLEAN(false));
  signature.AddKeywordOnly(Identifier("fps"), duckdb::LogicalType::DOUBLE, Value::DOUBLE(0));
  TableFunction function(name, std::move(signature), ImageFmp4Scan, bind, InitGlobalState);
  loader.RegisterFunction(std::move(function));
}

}

void RegisterMcapImageFmp4Functions(ExtensionLoader& loader) {
  RegisterOne(loader, "mcap_images_fmp4_init", InitBind, {duckdb::LogicalType::VARCHAR});
  RegisterOne(loader, "mcap_images_fmp4_init", InitBind,
              {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER});
  RegisterOne(loader, "mcap_images_fmp4_gops", GopsBind, {duckdb::LogicalType::VARCHAR});
  RegisterOne(loader, "mcap_images_fmp4_gops", GopsBind,
              {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER});
  RegisterOne(loader, "mcap_images_fmp4_frames", FramesBind, {duckdb::LogicalType::VARCHAR});
  RegisterOne(loader, "mcap_images_fmp4_frames", FramesBind,
              {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER});
}

}
