#include "catch.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mcap_chunk_cache.hpp"
#include "mcap_chunk_windows.hpp"
#include "mcap_codec.hpp"
#include "mcap_container.hpp"
#include "mcap_episode.hpp"
#include "mcap_function_common.hpp"
#include "mcap_h264.hpp"
#include "mcap_source.hpp"
#include "mcap_writer.hpp"

#include "physical_ai/mcap/test/mcap_test_support.hpp"
#include "physical_ai/test_support/h264_sps_test_support.hpp"
#include "test_support/test_helpers.hpp"

namespace {

using hyleon::testing::CompressedVideoMessage;
using hyleon::testing::ImageMessages;
using hyleon::testing::ScratchPath;
using hyleon::testing::SpsAnnexB;
using hyleon::testing::WithoutSummaryPointer;
using hyleon::testing::WriteBytes;

std::string SampleContainer() {
  return duckdb::physical_ai::WriteMcap(ImageMessages(), "ros2", "hyleon");
}

std::string AvccUnit(uint8_t nal_header) {
  std::string unit;
  const std::array<char, 4> size = {0, 0, 0, 2};
  unit.append(size.data(), size.size());
  unit.push_back(static_cast<char>(nal_header));
  unit.push_back(static_cast<char>(0x88));
  return unit;
}

std::string AnnexBUnit(uint8_t nal_header) {
  std::string unit("\x00\x00\x00\x01", 4);
  unit.push_back(static_cast<char>(nal_header));
  unit.push_back(static_cast<char>(0x88));
  return unit;
}

std::string Varint(uint64_t value) {
  std::string bytes;
  while (value >= 0x80) {
    bytes.push_back(static_cast<char>((value & 0x7fU) | 0x80U));
    value >>= 7U;
  }
  bytes.push_back(static_cast<char>(value));
  return bytes;
}

std::string CompressedVideoPayload(uint64_t seconds, uint64_t nanos) {
  std::string stamp;
  stamp += Varint(static_cast<uint64_t>(1) << 3U);
  stamp += Varint(seconds);
  stamp += Varint(static_cast<uint64_t>(2) << 3U);
  stamp += Varint(nanos);
  std::string payload;
  payload += Varint((static_cast<uint64_t>(1) << 3U) | 2U);
  payload += Varint(stamp.size());
  payload += stamp;
  payload += Varint((static_cast<uint64_t>(3) << 3U) | 2U);
  payload += Varint(4);
  payload += std::string("\x00\x00\x00\x01", 4);
  payload += Varint((static_cast<uint64_t>(4) << 3U) | 2U);
  payload += Varint(4);
  payload += std::string("h264", 4);
  return payload;
}

std::string SampleVideoContainer() {
  const std::string sps = SpsAnnexB(
      {.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 67, .crop_bottom = 4});
  const std::array<bool, 8> keyframes = {true, false, false, true, false, false, false, true};
  std::vector<duckdb::physical_ai::McapMessage> messages;
  for (size_t index = 0; index < 8; index++) {
    const std::string frame =
        std::span(keyframes)[index] ? sps + AnnexBUnit(0x65) : AnnexBUnit(0x41);
    messages.push_back(
        CompressedVideoMessage({"/cam_0/compressed", 1000000000LL + static_cast<int64_t>(index),
                                static_cast<uint32_t>(index), frame}));
  }
  return duckdb::physical_ai::WriteMcap(messages, "ros2", "hyleon");
}

void WriteSampleVideo(const std::string& path) {
  WriteBytes(path, SampleVideoContainer());
}

struct SampleRecordFields {
  std::string profile;
  std::string library;
  std::vector<std::string> topics;
  std::vector<uint64_t> log_times;
  size_t schemas = 0;
};

void VisitSampleRecord(SampleRecordFields& fields, const duckdb::physical_ai::McapRecord& record) {
  switch (record.kind) {
    case duckdb::physical_ai::McapRecord::Kind::Header:
      fields.profile = std::string(record.profile);
      fields.library = std::string(record.library);
      break;
    case duckdb::physical_ai::McapRecord::Kind::Schema:
      fields.schemas++;
      REQUIRE((std::string(record.name) == "sensor_msgs/msg/Image"));
      break;
    case duckdb::physical_ai::McapRecord::Kind::Channel:
      fields.topics.emplace_back(record.topic);
      REQUIRE((std::string(record.message_encoding) == "json"));
      break;
    case duckdb::physical_ai::McapRecord::Kind::Message:
      fields.log_times.push_back(record.log_time_ns);
      REQUIRE((record.payload.size() == 16));
      break;
    case duckdb::physical_ai::McapRecord::Kind::Statistics:
      break;
  }
}

void RequireSampleRecords(const SampleRecordFields& fields) {
  REQUIRE((fields.schemas == 2));
  REQUIRE((fields.topics.size() == 4));
  REQUIRE((fields.topics[0] == "/cam_0/image_raw"));
  REQUIRE((fields.topics[1] == "/cam_1/image_raw"));
  REQUIRE((fields.log_times.size() == 3));
  REQUIRE((fields.log_times[0] == 1000000000ULL));
  REQUIRE((fields.profile == "ros2"));
  REQUIRE((fields.library == "hyleon"));
}

}

TEST_CASE("the reader walks every record of a container", "[mcap_reader]") {
  const auto file = SampleContainer();
  SampleRecordFields fields;

  duckdb::physical_ai::VisitMcapRecords(file, [&](const duckdb::physical_ai::McapRecord& record) {
    VisitSampleRecord(fields, record);
  });

  RequireSampleRecords(fields);
}

struct ReversedChunkSummary {
  std::shared_ptr<const duckdb::physical_ai::McapSummary> summary;
  duckdb::LanceObjectLocation location;
};

ReversedChunkSummary ReversedChunkFile(const ScratchPath& path,
                                       const hyleon::testing::ChunkedVideoContainer& container) {
  WriteBytes(path, container.bytes);
  ReversedChunkSummary file;
  file.location.uri = path;
  file.summary = duckdb::physical_ai::OpenEpisodeSummary(file.location);
  return file;
}

void RequireChunkOffsets(const hyleon::testing::ChunkedVideoContainer& container) {
  REQUIRE((container.chunk_offsets[0] < container.chunk_offsets[1]));
  REQUIRE((container.chunk_offsets[1] < container.chunk_offsets[2]));
  REQUIRE((container.summary_chunk_offsets[0] > container.summary_chunk_offsets[1]));
  REQUIRE((container.summary_chunk_offsets[1] > container.summary_chunk_offsets[2]));
}

void RequireSameFrames(const std::vector<duckdb::physical_ai::McapVideoFrame>& window_frames,
                       const std::vector<duckdb::physical_ai::McapVideoFrame>& whole_frames) {
  REQUIRE((window_frames.size() == whole_frames.size()));
  for (size_t index = 0; index < window_frames.size(); index++) {
    REQUIRE((window_frames[index].frame_index == index));
    REQUIRE((window_frames[index].log_time_ns == whole_frames[index].log_time_ns));
    REQUIRE((window_frames[index].annexb == whole_frames[index].annexb));
  }
}

TEST_CASE("a window read keeps every chunk when the summary lists them out of order",
          "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_reversed_chunk_index.mcap");
  const auto container = hyleon::testing::ChunkedVideoContainerBytes(true);
  const auto file = ReversedChunkFile(path, container);
  const auto summary = file.summary;
  REQUIRE((summary->chunks.size() == container.chunk_offsets.size()));
  RequireChunkOffsets(container);

  const duckdb::physical_ai::McapEpisode windows(file.location, summary,
                                                 duckdb::physical_ai::McapFamily::Video);
  const duckdb::physical_ai::McapEpisode whole(path);
  REQUIRE((windows.VideoTracks().size() == 1));
  REQUIRE((whole.VideoTracks().size() == 1));
  const auto& window_frames = windows.VideoTracks()[0].frames;
  const auto& whole_frames = whole.VideoTracks()[0].frames;
  REQUIRE((window_frames.size() == container.frame_count));
  REQUIRE((whole_frames.size() == container.frame_count));
  RequireSameFrames(window_frames, whole_frames);
}

TEST_CASE("a timestamp past the BIGINT range is refused instead of wrapping negative",
          "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_beyond_int64.mcap");
  const auto container = hyleon::testing::ChunkedVideoContainerBytes(
      false, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) - 1000ULL);
  WriteBytes(path, container.bytes);

  duckdb::LanceObjectLocation location;
  location.uri = path;
  const auto summary = duckdb::physical_ai::OpenEpisodeSummary(location);
  REQUIRE((summary->chunks.size() == container.chunk_offsets.size()));

  const duckdb::physical_ai::McapEpisode episode(location, summary,
                                                 duckdb::physical_ai::McapFamily::Video);
  REQUIRE((episode.VideoTracks().size() == 1));
  REQUIRE((episode.VideoTracks()[0].frames.size() == container.frame_count));
  const auto beyond = episode.VideoTracks()[0].frames.back().log_time_ns;
  REQUIRE((beyond > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
  REQUIRE_THROWS_AS(duckdb::physical_ai::TimeOf(beyond), duckdb::InvalidInputException);
}

TEST_CASE("chunks sharing a merged window read the chunk cache once", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_window_cursor.mcap");
  const auto container = hyleon::testing::ChunkedVideoContainerBytes(false);
  WriteBytes(path, container.bytes);

  duckdb::LanceObjectLocation location;
  location.uri = path;
  const auto summary = duckdb::physical_ai::OpenEpisodeSummary(location);
  REQUIRE((summary->chunks.size() == container.chunk_offsets.size()));

  duckdb::physical_ai::McapChunkWindowCursor cursor(
      location, summary, [](const duckdb::physical_ai::McapChunkSummary&) { return true; },
      duckdb::physical_ai::McapTimeWindow{0, 0});
  size_t chunks = 0;
  duckdb::physical_ai::McapChunkWindowCursor::Chunk chunk;
  while (cursor.Next(chunk)) {
    REQUIRE_FALSE(chunk.bytes.empty());
    chunks++;
  }
  REQUIRE((chunks == container.chunk_offsets.size()));
  REQUIRE((cursor.WindowReads() == 1));
}

TEST_CASE("a chunk whose end time is unknown stays inside the window", "[mcap_reader]") {
  duckdb::physical_ai::McapChunkSummary chunk;
  chunk.message_start_time = 5000;
  chunk.message_end_time = 0;
  REQUIRE(duckdb::physical_ai::McapChunkWindows::ChunkInWindow(
      chunk, duckdb::physical_ai::McapTimeWindow{1000, 0}));
  chunk.message_end_time = 999;
  REQUIRE_FALSE(duckdb::physical_ai::McapChunkWindows::ChunkInWindow(
      chunk, duckdb::physical_ai::McapTimeWindow{1000, 0}));
}

TEST_CASE("bytes that are not a container are refused", "[mcap_reader]") {
  std::string const not_a_container = "this is not an mcap file";
  REQUIRE_THROWS_AS(duckdb::physical_ai::VisitMcapRecords(
                        not_a_container, [](const duckdb::physical_ai::McapRecord&) {}),
                    duckdb::InvalidInputException);
}

TEST_CASE("an AVCC access unit is rewritten as Annex-B", "[mcap_reader]") {
  const auto annexb = duckdb::physical_ai::H264AnnexB(AvccUnit(0x65));
  REQUIRE((annexb.size() == 6));
  REQUIRE((static_cast<uint8_t>(annexb[0]) == 0));
  REQUIRE((static_cast<uint8_t>(annexb[1]) == 0));
  REQUIRE((static_cast<uint8_t>(annexb[2]) == 0));
  REQUIRE((static_cast<uint8_t>(annexb[3]) == 1));

  const auto scan = duckdb::physical_ai::ScanH264(annexb);
  REQUIRE(scan.has_idr);
  REQUIRE((scan.width == 0));
  REQUIRE((scan.height == 0));
}

TEST_CASE("a four byte start code does not grow the scanned SPS", "[mcap_reader]") {
  const auto sps = SpsAnnexB(
      {.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 67, .crop_bottom = 4});
  const auto annexb = sps + AnnexBUnit(0x65);
  const auto scan = duckdb::physical_ai::ScanH264(annexb);
  REQUIRE(scan.has_idr);
  REQUIRE((scan.sps.size() == sps.size() - 4));
  REQUIRE((std::string(scan.sps) == sps.substr(4)));
}

TEST_CASE("the access unit scan refuses an empty NAL unit", "[mcap_reader]") {
  const std::string three_byte("\x00\x00\x01\x00\x00\x01\x65\x88", 8);
  REQUIRE_THROWS_AS(duckdb::physical_ai::ScanH264(three_byte), duckdb::InvalidInputException);
  const std::string four_byte("\x00\x00\x00\x01\x00\x00\x00\x01\x65\x88", 10);
  REQUIRE_THROWS_AS(duckdb::physical_ai::ScanH264(four_byte), duckdb::InvalidInputException);
}

TEST_CASE("an access unit that is already Annex-B is copied unchanged", "[mcap_reader]") {
  const std::string unit("\x00\x00\x00\x01\x41\x99", 6);
  const auto annexb = duckdb::physical_ai::H264AnnexB(unit);
  REQUIRE((annexb == unit));
  const auto scan = duckdb::physical_ai::ScanH264(annexb);
  REQUIRE(!scan.has_idr);
}

TEST_CASE("an access unit without a start code or length prefix is refused", "[mcap_reader]") {
  REQUIRE_THROWS_AS(duckdb::physical_ai::H264AnnexB(std::string("\x41\x99")),
                    duckdb::InvalidInputException);
}

TEST_CASE("the last parameter sets prefix a segment built from frame payloads", "[mcap_reader]") {
  const auto sps = SpsAnnexB(
      {.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 67, .crop_bottom = 4});
  const auto pps = AnnexBUnit(0x68);
  duckdb::physical_ai::McapH264ParameterSets sets;
  sets.Merge(sps + AnnexBUnit(0x65));
  REQUIRE((sets.sps == sps.substr(4)));
  REQUIRE(sets.pps.empty());
  sets.Merge(pps + AnnexBUnit(0x41));
  REQUIRE((sets.pps == pps.substr(4)));

  const auto first = AnnexBUnit(0x65);
  const auto second = AnnexBUnit(0x41);
  const std::array<std::string_view, 2> payloads = {first, second};
  const auto segment = duckdb::physical_ai::McapH264Segment(sets, payloads);
  REQUIRE((duckdb::physical_ai::McapH264PrefixBytes(sets) == sps.size() + pps.size()));
  REQUIRE((segment.size() == sps.size() + pps.size() + first.size() + second.size()));
  REQUIRE((segment.compare(0, sps.size(), sps) == 0));
  REQUIRE((segment.compare(sps.size(), pps.size(), pps) == 0));
  REQUIRE((segment.compare(sps.size() + pps.size(), first.size(), first) == 0));
  REQUIRE((segment.substr(sps.size() + pps.size() + first.size()) == second));
}

TEST_CASE("an SPS whose macroblock count would wrap is refused", "[mcap_reader]") {
  REQUIRE_THROWS_AS(
      duckdb::physical_ai::ScanH264(SpsAnnexB(
          {.pic_width_in_mbs_minus1 = 0x10000000U, .pic_height_in_map_units_minus1 = 67})),
      duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(
      duckdb::physical_ai::ScanH264(SpsAnnexB(
          {.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 0xFFFFFFFEU})),
      duckdb::InvalidInputException);
}

TEST_CASE("an SPS whose crop values would wrap is refused", "[mcap_reader]") {
  REQUIRE_THROWS_AS(duckdb::physical_ai::ScanH264(SpsAnnexB({.pic_width_in_mbs_minus1 = 119,
                                                             .pic_height_in_map_units_minus1 = 67,
                                                             .crop_left = 0x80000000U,
                                                             .crop_right = 0x80000000U})),
                    duckdb::InvalidInputException);
}

TEST_CASE("an SPS in the standard field order reports the picture size", "[mcap_reader]") {
  SECTION("a picture without cropping keeps its macroblock height") {
    const auto scan = duckdb::physical_ai::ScanH264(
        SpsAnnexB({.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 67}));
    REQUIRE((scan.width == 1920));
    REQUIRE((scan.height == 1088));
  }

  SECTION("cropping four rows off the bottom reports the display height") {
    const auto scan = duckdb::physical_ai::ScanH264(SpsAnnexB(
        {.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 67, .crop_bottom = 4}));
    REQUIRE((scan.width == 1920));
    REQUIRE((scan.height == 1080));
  }
}

TEST_CASE("an SPS with chroma information reports the picture size", "[mcap_reader]") {
  SECTION("High profile 4:2:0 crops in luma units of two samples") {
    const auto scan = duckdb::physical_ai::ScanH264(SpsAnnexB({.profile = {.profile_idc = 100},
                                                               .pic_width_in_mbs_minus1 = 119,
                                                               .pic_height_in_map_units_minus1 = 67,
                                                               .crop_bottom = 4}));
    REQUIRE((scan.width == 1920));
    REQUIRE((scan.height == 1080));
  }

  SECTION("High 4:2:2 crops the height in single sample units") {
    const auto scan = duckdb::physical_ai::ScanH264(
        SpsAnnexB({.profile = {.profile_idc = 122, .chroma_format_idc = 2},
                   .pic_width_in_mbs_minus1 = 119,
                   .pic_height_in_map_units_minus1 = 67,
                   .crop_bottom = 8}));
    REQUIRE((scan.width == 1920));
    REQUIRE((scan.height == 1080));
  }

  SECTION("High 4:4:4 crops both axes in single sample units") {
    const auto scan = duckdb::physical_ai::ScanH264(
        SpsAnnexB({.profile = {.profile_idc = 244, .chroma_format_idc = 3},
                   .pic_width_in_mbs_minus1 = 119,
                   .pic_height_in_map_units_minus1 = 67,
                   .crop_bottom = 8}));
    REQUIRE((scan.width == 1920));
    REQUIRE((scan.height == 1080));
  }

  SECTION("High 4:4:4 with a separate colour plane reports the same size") {
    const auto scan = duckdb::physical_ai::ScanH264(SpsAnnexB(
        {.profile = {.profile_idc = 244, .chroma_format_idc = 3, .separate_colour_plane = 1},
         .pic_width_in_mbs_minus1 = 119,
         .pic_height_in_map_units_minus1 = 67,
         .crop_bottom = 8}));
    REQUIRE((scan.width == 1920));
    REQUIRE((scan.height == 1080));
  }

  SECTION("a chroma_format_idc above three is refused") {
    REQUIRE_THROWS_AS(duckdb::physical_ai::ScanH264(
                          SpsAnnexB({.profile = {.profile_idc = 100, .chroma_format_idc = 4},
                                     .pic_width_in_mbs_minus1 = 119,
                                     .pic_height_in_map_units_minus1 = 67,
                                     .crop_bottom = 4})),
                      duckdb::InvalidInputException);
  }
}

TEST_CASE("an episode lists the topics it read", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_test.mcap");
  WriteBytes(path, SampleContainer());

  duckdb::physical_ai::McapEpisode const episode(path);
  REQUIRE((episode.Profile() == "ros2"));
  REQUIRE((episode.Library() == "hyleon"));
  REQUIRE((episode.MessageCount() == 3));
  REQUIRE((episode.StartTimeNs() == 1000000000ULL));
  REQUIRE((episode.EndTimeNs() == 1000000002ULL));
  const auto& topics = episode.Topics();
  REQUIRE((topics.size() == 2));
  REQUIRE((topics[0].topic == "/cam_0/image_raw"));
  REQUIRE((topics[0].message_count == 2));
  REQUIRE((topics[1].message_count == 1));
  REQUIRE(episode.VideoTracks().empty());
  REQUIRE(episode.ImuTracks().empty());
}

TEST_CASE("a container without video yields no access units", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_units_test.mcap");
  WriteBytes(path, SampleContainer());

  duckdb::LanceObjectLocation location;
  location.uri = path;
  const auto summary = std::make_shared<const duckdb::physical_ai::McapSummary>();
  duckdb::physical_ai::McapAccessUnitReader reader(location, summary);
  duckdb::physical_ai::McapAccessUnit unit;
  REQUIRE_FALSE(reader.Next(unit));
}

TEST_CASE("an episode path outside the filesystem is refused", "[mcap_reader]") {
  REQUIRE_THROWS_AS(duckdb::physical_ai::McapEpisode("/tmp/definitely-not-an-episode.mcap"),
                    duckdb::InvalidInputException);
}

namespace {

constexpr std::array<uint32_t, 5> kSplitGopFrameCounts = {2, 1, 2, 2, 1};
constexpr std::array<bool, 5> kSplitGopKeyframeStarts = {true, false, true, false, true};

constexpr std::array<uint32_t, 3> kWideGopFirstFrames = {0, 3, 7};
constexpr std::array<uint32_t, 3> kWideGopFrameCounts = {3, 4, 1};

void VerifySingleFrameGopSegments(const std::vector<duckdb::physical_ai::McapVideoGop>& single) {
  REQUIRE((single.size() == 8));
  for (size_t index = 0; index < single.size(); index++) {
    REQUIRE((single[index].gop_index == index));
    REQUIRE((single[index].first_frame_index == index));
    REQUIRE((single[index].frame_count == 1));
    REQUIRE((single[index].starts_with_keyframe == (index == 0 || index == 3 || index == 7)));
    REQUIRE(!single[index].segment.empty());
  }
}

void VerifySingleFrameGopFrames(const std::vector<duckdb::physical_ai::McapVideoFrame>& frames) {
  for (size_t index = 0; index < frames.size(); index++) {
    REQUIRE((frames[index].gop_index == index));
    REQUIRE((frames[index].frame_index_in_gop == 0));
  }
}

void VerifySingleFrameGops(const duckdb::physical_ai::McapEpisode& episode) {
  VerifySingleFrameGopSegments(episode.Gops(0, 1));
  VerifySingleFrameGopFrames(episode.VideoTracks()[0].frames);
}

void VerifyWideGopSegments(const duckdb::physical_ai::McapEpisode& episode) {
  const auto& wide = episode.Gops(0, 20);
  for (size_t index = 0; index < wide.size(); index++) {
    REQUIRE((wide[index].gop_index == index));
    REQUIRE((wide[index].first_frame_index == std::span(kWideGopFirstFrames)[index]));
    REQUIRE((wide[index].frame_count == std::span(kWideGopFrameCounts)[index]));
    REQUIRE(wide[index].starts_with_keyframe);
  }
}

void VerifyWideGops(const duckdb::physical_ai::McapEpisode& episode) {
  const auto& frames = episode.VideoTracks()[0].frames;
  REQUIRE((episode.Gops(0, 20).size() == 3));
  VerifyWideGopSegments(episode);
  REQUIRE((frames[1].gop_index == 0));
  REQUIRE((frames[1].frame_index_in_gop == 1));
  REQUIRE((frames[6].gop_index == 1));
  REQUIRE((frames[6].frame_index_in_gop == 3));
}

std::string FramePayloads(const std::vector<duckdb::physical_ai::McapVideoFrame>& frames) {
  std::string payloads;
  for (const auto& frame : frames) {
    payloads += frame.annexb;
  }
  return payloads;
}

std::string SplitGopPayloads(const std::vector<duckdb::physical_ai::McapVideoGop>& split,
                             std::optional<size_t> prefix) {
  std::string payloads;
  for (const auto& gop : split) {
    payloads += gop.segment.substr(prefix.value_or(static_cast<size_t>(gop.prefix_bytes)));
  }
  return payloads;
}

std::string SplitGopPayloadsByPrefix(const std::vector<duckdb::physical_ai::McapVideoGop>& split) {
  for (const auto& entry : split) {
    REQUIRE((entry.prefix_bytes <= entry.segment.size()));
  }
  return SplitGopPayloads(split, std::nullopt);
}

void VerifySplitGops(const std::vector<duckdb::physical_ai::McapVideoGop>& split,
                     const std::string& sps) {
  REQUIRE((split.size() == 5));
  for (size_t index = 0; index < split.size(); index++) {
    REQUIRE((split[index].gop_index == index));
    REQUIRE((split[index].frame_count == std::span(kSplitGopFrameCounts)[index]));
    REQUIRE((split[index].starts_with_keyframe == std::span(kSplitGopKeyframeStarts)[index]));
    REQUIRE((split[index].segment.compare(0, sps.size(), sps) == 0));
  }
}

void VerifySplitGopSegments(const std::vector<duckdb::physical_ai::McapVideoGop>& split,
                            const std::string& sps) {
  for (const auto& gop : split) {
    REQUIRE((gop.segment.size() > sps.size()));
  }
}

void VerifySplitGopPrefixes(const std::vector<duckdb::physical_ai::McapVideoGop>& gops) {
  REQUIRE((gops.size() == 5));
  for (size_t index = 0; index < gops.size(); index++) {
    REQUIRE((gops[index].gop_index == index));
    REQUIRE((gops[index].frame_count == std::span(kSplitGopFrameCounts)[index]));
    REQUIRE((gops[index].starts_with_keyframe == std::span(kSplitGopKeyframeStarts)[index]));
    REQUIRE((gops[index].prefix_bytes > 0));
  }
}

void VerifySplitGopReads(const std::vector<duckdb::physical_ai::McapVideoGop>& gops) {
  for (const auto& entry : gops) {
    REQUIRE((entry.prefix_bytes <= entry.segment.size()));
  }
}

}

TEST_CASE("an episode caps every gop at the requested frame count", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_gops.mcap");
  WriteSampleVideo(path);

  const duckdb::physical_ai::McapEpisode episode(path);
  REQUIRE((episode.VideoTracks().size() == 1));
  REQUIRE((episode.VideoTracks()[0].frames.size() == 8));

  VerifySingleFrameGops(episode);
  VerifyWideGops(episode);
}

TEST_CASE("a gop cut by the frame limit keeps the parameter sets of its run", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_gop_split.mcap");
  WriteSampleVideo(path);

  const duckdb::physical_ai::McapEpisode episode(path);
  const auto& split = episode.Gops(0, 2);
  const std::string sps = SpsAnnexB(
      {.pic_width_in_mbs_minus1 = 119, .pic_height_in_map_units_minus1 = 67, .crop_bottom = 4});
  VerifySplitGops(split, sps);
  VerifySplitGopSegments(split, sps);
  REQUIRE((SplitGopPayloads(split, sps.size()) == FramePayloads(episode.VideoTracks()[0].frames)));
}

TEST_CASE("the gop reader caps every group at the requested frame count", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_gop_reader.mcap");
  WriteSampleVideo(path);

  duckdb::LanceObjectLocation location;
  location.uri = path;
  const auto summary = std::make_shared<const duckdb::physical_ai::McapSummary>();
  duckdb::physical_ai::McapGopReader reader(location, summary, 2);
  std::vector<duckdb::physical_ai::McapVideoGop> gops;
  duckdb::physical_ai::McapVideoGop gop;
  while (reader.Next(gop)) {
    gops.push_back(std::move(gop));
  }
  VerifySplitGopPrefixes(gops);
  VerifySplitGopReads(gops);
  const duckdb::physical_ai::McapEpisode episode(path);
  REQUIRE((SplitGopPayloadsByPrefix(gops) == FramePayloads(episode.VideoTracks()[0].frames)));
}

TEST_CASE("the chunk cache serves bytes written after its generation moved", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_cache_generation.mcap");
  WriteBytes(path, "AAAAAAAA");

  duckdb::LanceObjectLocation location;
  location.uri = path;
  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  REQUIRE((*cache.Read(location, 0, 8) == "AAAAAAAA"));

  WriteBytes(path, "BBBBBBBB");
  REQUIRE((*cache.Read(location, 0, 8) == "AAAAAAAA"));

  duckdb::physical_ai::InvalidateMcapObjectCaches(location);
  REQUIRE((*cache.Read(location, 0, 8) == "BBBBBBBB"));

  cache.SetLimit(0);
}

TEST_CASE("a wrapped generation count does not revive an invalidated chunk", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_cache_generation_wrap.mcap");
  WriteBytes(path, "AAAAAAAA");

  duckdb::LanceObjectLocation location;
  location.uri = path;
  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  duckdb::physical_ai::InvalidateMcapObjectCaches(location);
  const auto before = duckdb::physical_ai::McapObjectCacheStamp(location.Identity());
  REQUIRE((before.generation == 1));
  REQUIRE((*cache.Read(location, 0, 8) == "AAAAAAAA"));

  WriteBytes(path, "BBBBBBBB");

  const auto capacity = duckdb::physical_ai::McapObjectCacheGenerationCapacity();
  REQUIRE((capacity > 1));
  for (std::size_t index = 0; index < capacity + 2; index++) {
    duckdb::LanceObjectLocation filler;
    filler.uri =
        "/tmp/hyleon_mcap_reader_cache_generation_wrap_filler_" + std::to_string(index) + ".mcap";
    duckdb::physical_ai::InvalidateMcapObjectCaches(filler);
  }
  REQUIRE((duckdb::physical_ai::McapObjectCacheGenerationCount() <= capacity));
  REQUIRE((duckdb::physical_ai::McapObjectCacheGeneration(location.Identity()) == 0));

  duckdb::physical_ai::InvalidateMcapObjectCaches(location);
  const auto after = duckdb::physical_ai::McapObjectCacheStamp(location.Identity());
  REQUIRE((after.generation == before.generation));
  REQUIRE((after.epoch > before.epoch));
  REQUIRE((*cache.Read(location, 0, 8) == "BBBBBBBB"));

  cache.SetLimit(0);
}

TEST_CASE("invalidating a location drops the chunk bytes it served", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_cache_invalidation.mcap");
  WriteBytes(path, "AAAAAAAA");

  duckdb::LanceObjectLocation location;
  location.uri = path;
  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  REQUIRE((*cache.Read(location, 0, 8) == "AAAAAAAA"));

  WriteBytes(path, "BBBBBBBB");
  duckdb::physical_ai::InvalidateMcapObjectCaches(location);
  REQUIRE((*cache.Read(location, 0, 8) == "BBBBBBBB"));

  WriteBytes(path, "CCCCCCCC");
  duckdb::physical_ai::InvalidateMcapObjectCaches(location);
  REQUIRE((*cache.Read(location, 0, 8) == "CCCCCCCC"));

  cache.SetLimit(0);
}

TEST_CASE("the cache budget follows the option value and stops at its ceiling", "[mcap_reader]") {
  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  const auto ceiling = duckdb::physical_ai::ChunkCache::kMaxBytes;
  cache.SetLimit(4096);
  REQUIRE((cache.Budget() == 4096));
  cache.SetLimit(ceiling);
  REQUIRE((cache.Budget() == ceiling));
  cache.SetLimit(ceiling * 2);
  REQUIRE((cache.Budget() == ceiling));
  cache.SetLimit(0);
  REQUIRE((cache.Budget() == duckdb::physical_ai::ChunkCache::kMinBytes));
}

TEST_CASE("interleaved reads keep each identity's bytes", "[mcap_reader]") {
  const ScratchPath first_path("/tmp/hyleon_mcap_reader_cache_first.mcap");
  const ScratchPath second_path("/tmp/hyleon_mcap_reader_cache_second.mcap");
  const ScratchPath first_tail("/tmp/hyleon_mcap_reader_cache_first_tail.mcap");
  const ScratchPath second_tail("/tmp/hyleon_mcap_reader_cache_second_tail.mcap");
  WriteBytes(first_path, "first-");
  WriteBytes(second_path, "second-");
  WriteBytes(first_tail, "identity");
  WriteBytes(second_tail, "identity");

  duckdb::LanceObjectLocation first;
  first.uri = first_path;
  duckdb::LanceObjectLocation second;
  second.uri = second_path;
  duckdb::LanceObjectLocation first_rest;
  first_rest.uri = first_tail;
  duckdb::LanceObjectLocation second_rest;
  second_rest.uri = second_tail;
  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  cache.SetLimit(64);
  for (int round = 0; round < 4; round++) {
    REQUIRE((*cache.Read(first, 0, 6) == "first-"));
    REQUIRE((*cache.Read(second, 0, 7) == "second-"));
    REQUIRE((*cache.Read(first_rest, 0, 8) == "identity"));
    REQUIRE((*cache.Read(second_rest, 0, 8) == "identity"));
  }
  cache.SetLimit(0);
}

TEST_CASE("a timestamp whose nanos leave the protobuf range is refused", "[mcap_reader]") {
  REQUIRE_THROWS_AS(
      duckdb::physical_ai::DecodeCompressedVideo(CompressedVideoPayload(1, 1000000000ULL)),
      duckdb::InvalidInputException);
}

TEST_CASE("a timestamp whose seconds varint overflows 64 bits is refused", "[mcap_reader]") {
  // The seconds field is a ten-byte varint whose tenth byte carries bit 1, above bit 63.
  // Read as a 64-bit value its payload bits above bit 0 fall off, so it decoded as seconds=0
  // instead of being refused.
  std::string stamp;
  stamp += Varint(static_cast<uint64_t>(1) << 3U);
  stamp.append(9, static_cast<char>(0x80));
  stamp.push_back(static_cast<char>(0x02));
  std::string payload;
  payload += Varint((static_cast<uint64_t>(1) << 3U) | 2U);
  payload += Varint(stamp.size());
  payload += stamp;
  payload += Varint((static_cast<uint64_t>(3) << 3U) | 2U);
  payload += Varint(4);
  payload += std::string("\x00\x00\x00\x01", 4);
  payload += Varint((static_cast<uint64_t>(4) << 3U) | 2U);
  payload += Varint(4);
  payload += std::string("h264", 4);
  REQUIRE_THROWS_AS(duckdb::physical_ai::DecodeCompressedVideo(payload),
                    duckdb::InvalidInputException);
}

TEST_CASE("a CDR payload with another representation names the bytes it carried", "[mcap_reader]") {
  const std::string payload("\x00\x02\x00\x00", 4);
  try {
    static_cast<void>(duckdb::physical_ai::DecodeImage(payload));
    FAIL("a CDR payload with an unsupported representation was accepted");
  } catch (const duckdb::InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("cdr: unsupported representation 0x0002") !=
             std::string::npos));
  }
}

TEST_CASE("a timestamp whose seconds would wrap the nanoseconds is refused", "[mcap_reader]") {
  REQUIRE_THROWS_AS(
      duckdb::physical_ai::DecodeCompressedVideo(CompressedVideoPayload(9223372037ULL, 0)),
      duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(
      duckdb::physical_ai::DecodeCompressedVideo(CompressedVideoPayload(18446744074ULL, 0)),
      duckdb::InvalidInputException);
}

TEST_CASE("a timestamp inside the protobuf range decodes without wrapping", "[mcap_reader]") {
  const auto video =
      duckdb::physical_ai::DecodeCompressedVideo(CompressedVideoPayload(1, 999999999ULL));
  REQUIRE(video.has_timestamp);
  REQUIRE((video.timestamp_ns == 1999999999LL));

  const auto encoded = duckdb::physical_ai::EncodeCompressedVideo(
      {.format = "h264", .data = "frame"}, -1500000000LL, "");
  const auto negative = duckdb::physical_ai::DecodeCompressedVideo(encoded);
  REQUIRE(negative.has_timestamp);
  REQUIRE((negative.timestamp_ns == -1500000000LL));
}

TEST_CASE("a negative timestamp inside the protobuf range decodes without wrapping",
          "[mcap_reader]") {
  const auto inclusive = duckdb::physical_ai::DecodeCompressedVideo(
      CompressedVideoPayload(18446744064486179579ULL, 999999999ULL));
  REQUIRE(inclusive.has_timestamp);
  REQUIRE((inclusive.timestamp_ns == -9223372036000000001LL));

  const auto lowest = duckdb::physical_ai::DecodeCompressedVideo(
      CompressedVideoPayload(18446744064486179579ULL, 145224192ULL));
  REQUIRE(lowest.has_timestamp);
  REQUIRE((lowest.timestamp_ns == std::numeric_limits<int64_t>::min()));

  const auto before = duckdb::physical_ai::DecodeCompressedVideo(
      CompressedVideoPayload(18446744064486179580ULL, 999999999ULL));
  REQUIRE(before.has_timestamp);
  REQUIRE((before.timestamp_ns == -9223372035000000001LL));
}

TEST_CASE("a negative timestamp one nanosecond below the protobuf range is refused",
          "[mcap_reader]") {
  REQUIRE_THROWS_AS(duckdb::physical_ai::DecodeCompressedVideo(
                        CompressedVideoPayload(18446744064486179579ULL, 145224191ULL)),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::physical_ai::DecodeCompressedVideo(
                        CompressedVideoPayload(18446744064486179579ULL, 0ULL)),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::physical_ai::DecodeCompressedVideo(
                        CompressedVideoPayload(18446744064486179578ULL, 0ULL)),
                    duckdb::InvalidInputException);
}

TEST_CASE("a negative frame timestamp near INT64_MIN round trips through the encoder",
          "[mcap_reader]") {
  const std::array<int64_t, 3> stamps = {-9223372036000000001LL, -9223372035000000001LL,
                                         std::numeric_limits<int64_t>::min()};
  for (const int64_t stamp : stamps) {
    const auto encoded =
        duckdb::physical_ai::EncodeCompressedVideo({.format = "h264", .data = "frame"}, stamp, "");
    const auto decoded = duckdb::physical_ai::DecodeCompressedVideo(encoded);
    REQUIRE(decoded.has_timestamp);
    REQUIRE((decoded.timestamp_ns == stamp));
  }
}

namespace {

constexpr size_t kSummarylessFrameBytes = (1ULL << 20U) + 4096ULL;

std::string SummarylessAccessUnit(bool keyframe) {
  std::string nal;
  nal.push_back(static_cast<char>(keyframe ? 0x65 : 0x41));
  nal.append(kSummarylessFrameBytes, static_cast<char>(0x88));
  std::string access_unit;
  const auto size = static_cast<uint32_t>(nal.size());
  for (int shift = 24; shift >= 0; shift -= 8) {
    access_unit.push_back(static_cast<char>((size >> static_cast<unsigned int>(shift)) & 0xFFU));
  }
  access_unit.append(nal);
  return access_unit;
}

std::string SummarylessVideoContainer() {
  const std::array<bool, 3> keyframes = {true, false, true};
  std::vector<duckdb::physical_ai::McapMessage> messages;
  for (size_t index = 0; index < keyframes.size(); index++) {
    messages.push_back(CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + static_cast<int64_t>(index),
         static_cast<uint32_t>(index), SummarylessAccessUnit(std::span(keyframes)[index])}));
  }
  return WithoutSummaryPointer(duckdb::physical_ai::WriteMcap(messages, "ros2", "hyleon"));
}

}

namespace {

void RequireSameFrameIdentity(const std::vector<duckdb::physical_ai::McapVideoFrame>& frames,
                              const std::vector<duckdb::physical_ai::McapVideoFrame>& whole_frames,
                              size_t index) {
  REQUIRE((frames[index].frame_index == index));
  REQUIRE((frames[index].log_time_ns == 1000000000ULL + index));
  REQUIRE((frames[index].annexb.size() == frames[0].annexb.size()));
  REQUIRE((frames[index].annexb == whole_frames[index].annexb));
}

void RequireSameFrameIdentity(
    const std::vector<duckdb::physical_ai::McapVideoFrame>& frames,
    const std::vector<duckdb::physical_ai::McapVideoFrame>& whole_frames) {
  for (size_t index = 0; index < frames.size(); index++) {
    RequireSameFrameIdentity(frames, whole_frames, index);
  }
  REQUIRE(frames[0].is_keyframe);
  REQUIRE_FALSE(frames[1].is_keyframe);
  REQUIRE(frames[2].is_keyframe);
}

void RequireSameVideoFrames(const duckdb::physical_ai::McapEpisode& windowed,
                            const duckdb::physical_ai::McapEpisode& whole) {
  REQUIRE((windowed.VideoTracks().size() == 1));
  REQUIRE((whole.VideoTracks().size() == 1));
  const auto& frames = windowed.VideoTracks()[0].frames;
  const auto& whole_frames = whole.VideoTracks()[0].frames;
  REQUIRE((frames.size() == 3));
  REQUIRE((whole_frames.size() == frames.size()));
  REQUIRE((frames[0].annexb.size() > duckdb::physical_ai::kMcapRecordWindowBytes));
  RequireSameFrameIdentity(frames, whole_frames);
}

}

TEST_CASE("a summaryless container reads video records across window boundaries", "[mcap_reader]") {
  const ScratchPath path("/tmp/hyleon_mcap_reader_summaryless_windows.mcap");
  const auto container = SummarylessVideoContainer();
  REQUIRE((container.size() > 2 * duckdb::physical_ai::kMcapRecordWindowBytes));
  WriteBytes(path, container);

  duckdb::LanceObjectLocation location;
  location.uri = path;
  const auto summary = duckdb::physical_ai::OpenEpisodeSummary(location);
  REQUIRE((summary->channels.empty()));
  REQUIRE((summary->chunks.empty()));

  const duckdb::physical_ai::McapEpisode windowed(location, summary,
                                                  duckdb::physical_ai::McapFamily::Video);
  const duckdb::physical_ai::McapEpisode whole(path);
  RequireSameVideoFrames(windowed, whole);
}

TEST_CASE("a summaryless whole-file scan skips the video messages the chunked path skips",
          "[mcap_reader]") {
  duckdb::physical_ai::McapMessage const h264 =
      CompressedVideoMessage({"/cam_0/compressed", 1000000000LL, 0, SummarylessAccessUnit(true)});
  duckdb::physical_ai::McapMessage const empty =
      CompressedVideoMessage({"/cam_0/compressed", 1000001000LL, 1, std::string()});
  duckdb::physical_ai::McapMessage h265 = h264;
  h265.log_time_ns = 1000002000LL;
  h265.sequence = 2;
  h265.data = duckdb::physical_ai::EncodeCompressedVideo(
      {.format = "h265", .data = SummarylessAccessUnit(false)});
  const std::vector<duckdb::physical_ai::McapMessage> messages = {h264, empty, h265};

  const ScratchPath whole_path("/tmp/hyleon_mcap_reader_whole_file_video_skip.mcap");
  WriteBytes(whole_path,
             WithoutSummaryPointer(duckdb::physical_ai::WriteMcap(messages, "ros2", "hyleon")));
  const ScratchPath chunked_path("/tmp/hyleon_mcap_reader_chunked_video_skip.mcap");
  {
    auto fs = duckdb::FileSystem::CreateLocal();
    duckdb::physical_ai::McapStreamWriter writer;
    writer.Open(*fs, chunked_path, {.profile = "ros2", .library = "hyleon"}, false);
    for (const auto& message : messages) {
      writer.Write(message);
    }
    writer.Finish();
  }

  auto read_units = [](const std::string& path) {
    duckdb::LanceObjectLocation location;
    location.uri = path;
    const auto summary = duckdb::physical_ai::OpenEpisodeSummary(location);
    duckdb::physical_ai::McapAccessUnitReader reader(location, summary);
    std::vector<std::pair<uint64_t, uint64_t>> units;
    duckdb::physical_ai::McapAccessUnit unit;
    while (reader.Next(unit)) {
      units.emplace_back(unit.frame_index, unit.log_time_ns);
    }
    return units;
  };
  const auto whole_units = read_units(whole_path);
  const auto chunked_units = read_units(chunked_path);
  REQUIRE((whole_units.size() == 1));
  REQUIRE((chunked_units == whole_units));
  REQUIRE((whole_units[0].second == 1000000000ULL));
}

TEST_CASE("concurrent readers of one chunk end up sharing the cached bytes", "[mcap_reader]") {
  constexpr uint64_t kLength = 4ULL * 1024ULL * 1024ULL;
  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  cache.SetLimit(32ULL * 1024ULL * 1024ULL);

  for (int round = 0; round < 8; round++) {
    std::string path_text = "/tmp/hyleon_mcap_reader_cache_concurrent_";
    path_text += std::to_string(round);
    path_text += ".mcap";
    const ScratchPath path(path_text);
    const char fill = static_cast<char>('A' + round);
    std::string payload;
    payload.reserve(kLength);
    payload.append(kLength, fill);
    WriteBytes(path, payload);

    duckdb::LanceObjectLocation location;
    location.uri = path;
    std::atomic<int> arrived{0};
    auto read = [&](std::shared_ptr<const std::string>* out) {
      arrived.fetch_add(1);
      while (arrived.load() < 2) {
        std::this_thread::yield();
      }
      *out = cache.Read(location, 0, kLength);
    };

    std::shared_ptr<const std::string> left;
    std::shared_ptr<const std::string> right;
    std::thread first(read, &left);
    std::thread second(read, &right);
    first.join();
    second.join();

    REQUIRE((left->size() == kLength));
    REQUIRE((right->size() == kLength));
    REQUIRE((*left == *right));
    REQUIRE(((*left)[0] == fill));
  }

  cache.SetLimit(0);
}
