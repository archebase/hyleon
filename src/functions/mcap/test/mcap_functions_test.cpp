#include "catch.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_codec.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_function_common.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_time.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::CdrWriter;
using ::hyleon::testing::CompressedVideoMessage;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::H264Frame;
using ::hyleon::testing::ImageMessage;
using ::hyleon::testing::ImageMessages;
using ::hyleon::testing::Rows;
using ::hyleon::testing::SchemaMessage;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WithoutSummaryPointer;
using ::hyleon::testing::WriteBytes;
using ::hyleon::testing::WriteMcapFile;

void WriteSampleEpisode(const std::string& path) {
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap(ImageMessages(), "ros2", "hyleon"));
}

void WriteSampleVideoEpisode(const std::string& path) {
  const std::array<bool, 8> keyframes = {true, false, false, true, false, false, false, true};
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  for (size_t index = 0; index < 8; index++) {
    messages.push_back(CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + static_cast<int64_t>(index),
         static_cast<uint32_t>(index), H264Frame(std::span(keyframes)[index])}));
  }
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon"));
}

void WriteChunkedVideoEpisode(const std::string& path) {
  const std::array<bool, 8> keyframes = {true, false, false, true, false, false, false, true};
  constexpr size_t kFrameBytes = 3ULL * 1024ULL * 1024ULL;
  auto fs = duckdb::FileSystem::CreateLocal();
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(*fs, path, {.profile = "ros2", .library = "hyleon"}, false);
  for (size_t index = 0; index < 8; index++) {
    writer.Write(CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + static_cast<int64_t>(index),
         static_cast<uint32_t>(index), H264Frame(std::span(keyframes)[index], kFrameBytes)}));
  }
  writer.Finish();
}

void WriteInterleavedChunkedVideoEpisode(const std::string& path) {
  const std::array<bool, 8> cam0_keyframes = {true, false, false, true, false, false, false, true};
  const std::array<bool, 8> cam1_keyframes = {true, false, false, false, false, false, false, true};
  constexpr size_t kFrameBytes = 3ULL * 1024ULL * 1024ULL;
  auto fs = duckdb::FileSystem::CreateLocal();
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(*fs, path, {.profile = "ros2", .library = "hyleon"}, false);
  for (size_t index = 0; index < 8; index++) {
    for (size_t cam = 0; cam < 2; cam++) {
      const bool keyframe =
          cam == 0 ? std::span(cam0_keyframes)[index] : std::span(cam1_keyframes)[index];
      writer.Write(
          CompressedVideoMessage({cam == 0 ? "/cam_0/compressed" : "/cam_1/compressed",
                                  1000000000LL + static_cast<int64_t>(index),
                                  static_cast<uint32_t>(index), H264Frame(keyframe, kFrameBytes)}));
    }
  }
  writer.Finish();
}

std::vector<std::vector<std::string>> ChunkedGopRows(duckdb::Connection& session,
                                                     const std::string& path, uint32_t gop_frames,
                                                     const std::string& filter) {
  auto result = session.Query(
      "SELECT gop_start_time_ns, frame_count, starts_with_keyframe, "
      "hash(segment_data) FROM mcap_video_gops('" +
      path + "', " + std::to_string(gop_frames) + ")" + filter + " ORDER BY gop_start_time_ns");
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  return Rows(*result);
}

}

duckdb::Value SingleValue(duckdb::QueryResult& result) {
  auto chunk = result.Fetch();
  REQUIRE(chunk);
  REQUIRE((chunk->size() == 1));
  return chunk->GetValue(0, 0);
}

TEST_CASE("the episode summary reads a container the engine wrote", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_test.mcap");
  WriteSampleEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  auto summary =
      session.Query("SELECT mcap_profile, mcap_library FROM mcap_episode('" + path + "')");
  if (summary->HasError()) {
    FAIL(summary->GetError());
  }
  const auto summary_rows = Rows(*summary);
  REQUIRE((summary_rows.size() == 1));
  REQUIRE((summary_rows[0][0] == "ros2"));
  REQUIRE((summary_rows[0][1] == "hyleon"));

  auto topics =
      session.Query("SELECT topic, message_count FROM mcap_topics('" + path + "') ORDER BY topic");
  REQUIRE((!topics->HasError()));
  const auto topic_rows = Rows(*topics);
  REQUIRE((topic_rows.size() == 2));
  REQUIRE((topic_rows[0][0] == "/cam_0/image_raw"));
  REQUIRE((topic_rows[0][1] == "2"));
  REQUIRE((topic_rows[1][0] == "/cam_1/image_raw"));
  REQUIRE((topic_rows[1][1] == "1"));
}

TEST_CASE("a channel summary maps to a topic with every field", "[mcap_functions]") {
  duckdb::hyleon::functions::mcap::McapChannelSummary channel;
  channel.channel_id = 7;
  channel.schema_id = 3;
  channel.topic = "/cam_0/image_raw";
  channel.schema_name = "sensor_msgs/msg/Image";
  channel.message_encoding = "cdr";
  channel.message_count = 42;

  const auto topic = duckdb::hyleon::functions::mcap::TopicOf(channel);
  REQUIRE((topic.channel_id == 7));
  REQUIRE((topic.schema_id == 3));
  REQUIRE((topic.topic == "/cam_0/image_raw"));
  REQUIRE((topic.schema_name == "sensor_msgs/msg/Image"));
  REQUIRE((topic.message_encoding == "cdr"));
  REQUIRE((topic.message_count == 42));
}

void RequireTopicChannelFields(duckdb::Connection& session, const std::string& path) {
  const auto topics = Rows(*session.Query(
      "SELECT t.topic, t.channel_id, t.schema_id, c.channel_id, c.schema_id "
      "FROM mcap_topics('" +
      path + "') t JOIN mcap_channels('" + path + "') c ON c.topic = t.topic ORDER BY t.topic"));
  REQUIRE((topics.size() == 2));
  for (const auto& row : topics) {
    REQUIRE((row[1] != "0"));
    REQUIRE((row[2] != "0"));
    REQUIRE((row[1] == row[3]));
    REQUIRE((row[2] == row[4]));
  }
}

void RequireTopicMessageCounts(duckdb::Connection& session, const std::string& path) {
  const auto counted = Rows(*session.Query(
      "SELECT t.message_count, (SELECT count(*) FROM mcap_messages('" + path +
      "') m WHERE m.topic = t.topic) FROM mcap_topics('" + path + "') t ORDER BY t.topic"));
  REQUIRE((counted.size() == 2));
  for (const auto& row : counted) {
    REQUIRE((row[0] == row[1]));
  }
}

void RequireTopicChannelsAgree(duckdb::Connection& session, const std::string& path) {
  const auto mismatched = Rows(
      *session.Query("SELECT count(*) FROM mcap_topics('" + path + "') t JOIN mcap_messages('" +
                     path + "') m ON m.topic = t.topic WHERE m.channel_id <> t.channel_id"));
  REQUIRE((mismatched[0][0] == "0"));
}

TEST_CASE("the topics of an episode carry the channel fields", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_topic_fields.mcap");
  WriteSampleEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  RequireTopicChannelFields(session, path);
  RequireTopicMessageCounts(session, path);
  RequireTopicChannelsAgree(session, path);
}

TEST_CASE("a topic log time comes from the summary message index", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  SECTION("a summary that carries a message index reports the recorded times") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_message_index.mcap");
    const auto container = ::hyleon::testing::TopicIndexContainerBytes(
        ::hyleon::testing::TopicIndexFlavor::MessageIndex);
    WriteBytes(path, container.bytes);

    const auto topics = Rows(*session.Query(
        "SELECT topic, first_log_time_ns, last_log_time_ns FROM mcap_topics('" + path + "')"));
    REQUIRE((topics.size() == 1));
    REQUIRE((topics[0][0] == "/cam_0/image_raw"));
    REQUIRE((topics[0][1] == std::to_string(container.first_log_time_ns)));
    REQUIRE((topics[0][2] == std::to_string(container.last_log_time_ns)));
  }

  SECTION("a summary without a chunk index leaves both columns unset") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_no_chunk_index.mcap");
    const auto container = ::hyleon::testing::TopicIndexContainerBytes(
        ::hyleon::testing::TopicIndexFlavor::NoChunkIndex);
    WriteBytes(path, container.bytes);

    const auto topics = Rows(*session.Query(
        "SELECT topic, message_count, first_log_time_ns, last_log_time_ns FROM mcap_topics('" +
        path + "')"));
    REQUIRE((topics.size() == 1));
    REQUIRE((topics[0][0] == "/cam_0/image_raw"));
    REQUIRE((topics[0][1] == "2"));
    REQUIRE((topics[0][2] == "NULL"));
    REQUIRE((topics[0][3] == "NULL"));
  }
}

namespace {

std::string TopicIndexContainerWithChunks(const std::vector<std::array<uint64_t, 2>>& times) {
  constexpr uint16_t ChannelId = 1;
  auto out = ::hyleon::testing::ContainerStart("ros2", "hand-crafted");
  std::string schema;
  ::hyleon::testing::PutU16(schema, 1);
  ::hyleon::testing::PutString(schema, "sensor_msgs/msg/Image");
  ::hyleon::testing::PutString(schema, "ros2msg");
  ::hyleon::testing::PutU32(schema, 0);
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  std::string channel;
  ::hyleon::testing::PutU16(channel, ChannelId);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/image_raw");
  ::hyleon::testing::PutString(channel, "cdr");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  struct ChunkIndex {
    uint64_t first_log_time_ns = 0;
    uint64_t last_log_time_ns = 0;
    uint64_t start_offset = 0;
    uint64_t length = 0;
    uint64_t index_offset = 0;
    uint64_t index_length = 0;
  };
  std::vector<ChunkIndex> chunks;
  for (const auto& pair : times) {
    const auto chunk = ::hyleon::testing::AppendTopicIndexChunk(out, ChannelId, pair);
    std::string entries;
    for (const auto log_time : pair) {
      ::hyleon::testing::PutU64(entries, log_time);
      ::hyleon::testing::PutU64(entries, 0);
    }
    std::string index_payload;
    ::hyleon::testing::PutU16(index_payload, ChannelId);
    ::hyleon::testing::PutU32(index_payload, static_cast<uint32_t>(entries.size()));
    index_payload.append(entries);
    const auto index_start = static_cast<uint64_t>(out.size());
    ::hyleon::testing::PutRecord(out, 0x07, index_payload);
    chunks.push_back({pair[0], pair[1], chunk.start_offset, chunk.length, index_start,
                      static_cast<uint64_t>(out.size()) - index_start});
  }
  ::hyleon::testing::PutRecord(out, 0x0F, "");
  const auto summary_start = static_cast<uint64_t>(out.size());
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  for (const auto& chunk : chunks) {
    std::string index;
    ::hyleon::testing::PutU64(index, chunk.first_log_time_ns);
    ::hyleon::testing::PutU64(index, chunk.last_log_time_ns);
    ::hyleon::testing::PutU64(index, chunk.start_offset);
    ::hyleon::testing::PutU64(index, chunk.length);
    std::string offsets;
    ::hyleon::testing::PutU16(offsets, ChannelId);
    ::hyleon::testing::PutU64(offsets, chunk.index_offset);
    ::hyleon::testing::PutU32(index, static_cast<uint32_t>(offsets.size()));
    index.append(offsets);
    ::hyleon::testing::PutU64(index, chunk.index_length);
    ::hyleon::testing::PutString(index, "");
    ::hyleon::testing::PutU64(index, chunk.length);
    ::hyleon::testing::PutU64(index, chunk.length);
    ::hyleon::testing::PutRecord(out, 0x08, index);
  }
  ::hyleon::testing::ContainerEnd(out, summary_start);
  return out;
}

}

TEST_CASE("mcap_topics reads the time range across every chunk, not just the first and the last",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_topics_middle_chunk.mcap");
  ::hyleon::testing::WriteBytes(
      path, TopicIndexContainerWithChunks({{200, 201}, {100, 300}, {150, 151}}));

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto topics = Rows(*session.Query(
      "SELECT topic, message_count, first_log_time_ns, last_log_time_ns FROM mcap_topics('" + path +
      "')"));
  REQUIRE((topics.size() == 1));
  REQUIRE((topics[0][0] == "/cam_0/image_raw"));
  REQUIRE((topics[0][2] == "100"));
  REQUIRE((topics[0][3] == "300"));
}

TEST_CASE("a message index that is malformed is refused", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  SECTION("a message index window that ends inside a record is refused") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_truncated_message_index.mcap");
    const auto container = ::hyleon::testing::TopicIndexContainerBytes(
        ::hyleon::testing::TopicIndexFlavor::TruncatedIndexRecord);
    WriteBytes(path, container.bytes);

    auto result = session.Query("SELECT * FROM mcap_topics('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("message index record") != std::string::npos));
  }

  SECTION("a message index whose entries are not whole 16-byte rows is refused") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_ragged_message_index.mcap");
    const auto container = ::hyleon::testing::TopicIndexContainerBytes(
        ::hyleon::testing::TopicIndexFlavor::RaggedIndexEntries);
    WriteBytes(path, container.bytes);

    auto result = session.Query("SELECT * FROM mcap_topics('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("16-byte entries") != std::string::npos));
  }

  SECTION("a message index length that runs past the end of the object is refused") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_message_index_past_end.mcap");
    auto container = ::hyleon::testing::TopicIndexContainerBytes(
        ::hyleon::testing::TopicIndexFlavor::MessageIndex);
    ::hyleon::common::bytes::WriteU64At(container.bytes.data(),
                                        container.message_index_length_position,
                                        ::hyleon::common::bytes::ByteSwap(1ULL << 40U));
    WriteBytes(path, container.bytes);

    auto result = session.Query("SELECT * FROM mcap_topics('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("does not fit in the") != std::string::npos));
  }

  SECTION("a message index offset that starts past the end of the object is refused") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_message_index_offset_past_end.mcap");
    auto container = ::hyleon::testing::TopicIndexContainerBytes(
        ::hyleon::testing::TopicIndexFlavor::MessageIndex);
    ::hyleon::common::bytes::WriteU64At(
        container.bytes.data(), container.message_index_offset_position,
        ::hyleon::common::bytes::ByteSwap(container.bytes.size() + 1));
    WriteBytes(path, container.bytes);

    auto result = session.Query("SELECT * FROM mcap_topics('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("does not fit in the") != std::string::npos));
  }
}

TEST_CASE("a family the episode does not carry returns no rows", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_empty.mcap");
  WriteSampleEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto video = session.Query("SELECT count(*) FROM mcap_video_frames('" + path + "', 20)");
  REQUIRE((!video->HasError()));
  REQUIRE((Rows(*video)[0][0] == "0"));
}

TEST_CASE("an episode that does not exist is refused", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query("SELECT * FROM mcap_topics('/tmp/definitely-not-an-episode.mcap')");
  REQUIRE((result->HasError()));
}

std::vector<duckdb::hyleon::functions::mcap::McapMessage> ExportSourceMessages() {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(3);
  for (int index = 0; index < 3; index++) {
    auto message =
        SchemaMessage({.name = index == 2 ? "geometry_msgs/msg/PoseStamped" : "sensor_msgs/msg/Imu",
                       .data = index == 2 ? "PoseStamped" : "Imu"},
                      {.topic = index == 2 ? "/pose" : "/imu",
                       .log_time_ns = 1000000000LL + index,
                       .data = std::string(4, static_cast<char>('a' + index)),
                       .publish_time_ns = 900000000LL + index,
                       .sequence = 7 + static_cast<uint32_t>(index),
                       .sequence_set = true});
    message.channel_metadata = {{"source", index == 2 ? "pose" : "imu"}};
    messages.push_back(std::move(message));
  }
  return messages;
}

void CopyMessagesWithSchemas(duckdb::Connection& session, const std::string& source,
                             const std::string& exported) {
  const auto copy = session.Query(
      "COPY (SELECT m.topic, m.data, m.log_time_ns, m.publish_time_ns, m.sequence, "
      "       s.name AS schema_name, s.encoding AS schema_encoding, s.data AS schema_data, "
      "       c.message_encoding, c.metadata AS channel_metadata "
      "FROM mcap_messages('" +
      source +
      "') m "
      "JOIN mcap_channels('" +
      source +
      "') c ON c.topic = m.topic "
      "JOIN mcap_schemas('" +
      source +
      "') s ON s.schema_id = c.schema_id "
      "ORDER BY m.log_time_ns) TO '" +
      exported + "' (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
}

void RequireExportedSchemas(duckdb::Connection& session, const std::string& exported) {
  const auto schemas =
      Rows(*session.Query("SELECT name FROM mcap_schemas('" + exported + "') ORDER BY name"));
  REQUIRE((schemas.size() == 2));
  REQUIRE((schemas[0][0] == "geometry_msgs/msg/PoseStamped"));
  REQUIRE((schemas[1][0] == "sensor_msgs/msg/Imu"));
}

void RequireExportedChannels(duckdb::Connection& session, const std::string& exported) {
  const auto channels = Rows(
      *session.Query("SELECT topic, message_encoding, metadata FROM mcap_channels('" + exported +
                     "') "
                     "ORDER BY topic"));
  REQUIRE((channels.size() == 2));
  REQUIRE((channels[0][0] == "/imu"));
  REQUIRE((channels[0][1] == "cdr"));
  REQUIRE((channels[0][2].find("imu") != std::string::npos));
}

void RequireExportedMessages(duckdb::Connection& session, const std::string& exported) {
  const auto messages_back =
      Rows(*session.Query("SELECT sequence, log_time_ns, publish_time_ns, octet_length(data) "
                          "FROM mcap_messages('" +
                          exported + "') ORDER BY log_time_ns"));
  REQUIRE((messages_back.size() == 3));
  REQUIRE((messages_back[0][0] == "7"));
  REQUIRE((messages_back[0][2] == "900000000"));
  REQUIRE((messages_back[0][3] == "4"));
}

TEST_CASE("an export takes the schema and the encoding of each message", "[mcap_functions]") {
  const ScratchPath source("/tmp/hyleon_mcap_export_source.mcap");
  const ScratchPath exported("/tmp/hyleon_mcap_export_roundtrip.mcap");

  WriteMcapFile(source, ExportSourceMessages());

  EngineFixture fixture;
  auto& session = fixture.Session();

  CopyMessagesWithSchemas(session, source, exported);
  RequireExportedSchemas(session, exported);
  RequireExportedChannels(session, exported);
  RequireExportedMessages(session, exported);
}
TEST_CASE("a track whose span runs backwards past a BIGINT reports no negative fps",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_beyond_int64_tracks.mcap");
  constexpr uint64_t kChannelId = 1;
  const auto beyond = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  auto out = ::hyleon::testing::ContainerStart("ros2", "hand-crafted");
  std::string schema;
  ::hyleon::testing::PutU16(schema, 1);
  ::hyleon::testing::PutString(schema, "foxglove.CompressedVideo");
  ::hyleon::testing::PutString(schema, "protobuf");
  ::hyleon::testing::PutU32(schema, 0);
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  std::string channel;
  ::hyleon::testing::PutU16(channel, kChannelId);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/compressed");
  ::hyleon::testing::PutString(channel, "protobuf");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  std::string records;
  for (size_t index = 0; index < 2; index++) {
    const auto log_time = index == 0 ? beyond : 1ULL;
    std::string message;
    ::hyleon::testing::PutU16(message, kChannelId);
    ::hyleon::testing::PutU32(message, static_cast<uint32_t>(index));
    ::hyleon::testing::PutU64(message, log_time);
    ::hyleon::testing::PutU64(message, log_time);
    message.append(duckdb::hyleon::functions::mcap::EncodeCompressedVideo(
        {.format = "h264", .data = H264Frame(index == 0)}));
    ::hyleon::testing::PutRecord(records, 0x05, message);
  }
  std::string chunk;
  ::hyleon::testing::PutU64(chunk, beyond);
  ::hyleon::testing::PutU64(chunk, beyond);
  ::hyleon::testing::PutU64(chunk, static_cast<uint64_t>(records.size()));
  ::hyleon::testing::PutU32(chunk, 0);
  ::hyleon::testing::PutString(chunk, "");
  ::hyleon::testing::PutU64(chunk, static_cast<uint64_t>(records.size()));
  chunk.append(records);
  const auto chunk_offset = static_cast<uint64_t>(out.size());
  ::hyleon::testing::PutRecord(out, 0x06, chunk);
  ::hyleon::testing::PutRecord(out, 0x0F, "");
  const auto chunk_length = static_cast<uint64_t>(out.size()) - chunk_offset;
  std::string chunk_index;
  ::hyleon::testing::PutU64(chunk_index, beyond);
  ::hyleon::testing::PutU64(chunk_index, beyond);
  ::hyleon::testing::PutU64(chunk_index, chunk_offset);
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  std::string channel_offsets;
  ::hyleon::testing::PutU16(channel_offsets, kChannelId);
  ::hyleon::testing::PutU64(channel_offsets, 0);
  ::hyleon::testing::PutU32(chunk_index, static_cast<uint32_t>(channel_offsets.size()));
  chunk_index.append(channel_offsets);
  ::hyleon::testing::PutU64(chunk_index, 0);
  ::hyleon::testing::PutString(chunk_index, "");
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  WriteBytes(path, ::hyleon::testing::SummaryOf(
                       out, {{0x03, schema}, {0x04, channel}, {0x08, chunk_index}}));

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto topics = session.Query("SELECT first_log_time_ns FROM mcap_topics('" + path + "')");
  REQUIRE((!topics->HasError()));
  auto tracks =
      session.Query("SELECT source_topic, nominal_fps FROM mcap_video_tracks('" + path + "', 20)");
  REQUIRE((!tracks->HasError()));
  const auto rows = Rows(*tracks);
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][0] == "/cam_0/compressed"));
  REQUIRE((std::stod(rows[0][1]) >= 0.0));
  path.Remove();
}

TEST_CASE("blob_slice cuts one message out of the bytes that carry it", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto sliced =
      Rows(*session.Query("SELECT octet_length(blob_slice(unhex('01020304'), 1, 2)), "
                          "       blob_slice(unhex('01020304'), 1, 2) = unhex('0203')"));
  REQUIRE((sliced.size() == 1));
  REQUIRE((sliced[0][0] == "2"));
  REQUIRE((sliced[0][1] == "true"));

  const auto clamped =
      Rows(*session.Query("SELECT octet_length(blob_slice(unhex('01020304'), 2, 100))"));
  REQUIRE((clamped[0][0] == "2"));
  REQUIRE((session.Query("SELECT blob_slice(unhex('0102'), 5, 1)")->HasError()));
}

TEST_CASE("blob_slice writes each row of a chunk into its own column slot", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = Rows(*session.Query(
      "SELECT blob_slice(unhex('00010203040506'), i, 2)::VARCHAR, "
      "blob_slice(unhex('00010203040506'), i, 2) IS NULL FROM range(4) t(i) ORDER BY i"));
  REQUIRE((rows.size() == 4));
  REQUIRE((rows[0][0] == "\\x00\\x01"));
  REQUIRE((rows[1][0] == "\\x01\\x02"));
  REQUIRE((rows[2][0] == "\\x02\\x03"));
  REQUIRE((rows[3][0] == "\\x03\\x04"));
  for (const auto& row : rows) {
    REQUIRE((row[1] == "false"));
  }

  const auto nulls =
      Rows(*session.Query("SELECT count(*) FILTER (WHERE b IS NOT NULL), count(*) FROM (SELECT "
                          "blob_slice(unhex('0001'), CASE WHEN i = 1 THEN NULL ELSE 0 END, 1) AS b "
                          "FROM range(3) t(i)) q"));
  REQUIRE((nulls[0][0] == "2"));
  REQUIRE((nulls[0][1] == "3"));
}

namespace {

void WriteRecordsEpisode(const std::string& path) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(2);
  for (int index = 0; index < 2; index++) {
    auto message = ImageMessage({.log_time_ns = 2000000000LL + index,
                                 .data = std::string(8, static_cast<char>('a' + index)),
                                 .publish_time_ns = 1500000000LL + index,
                                 .sequence = 40 + static_cast<uint32_t>(index),
                                 .sequence_set = true});
    message.channel_metadata = {{"frame_id", "cam_0"}};
    messages.push_back(std::move(message));
  }
  WriteMcapFile(path, messages);
}

}

TEST_CASE("the record tables read the schemas, the channels and every message",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_test.mcap");
  WriteRecordsEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto schemas =
      Rows(*session.Query("SELECT name, encoding, data FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas.size() == 1));
  REQUIRE((schemas[0][0] == "sensor_msgs/msg/Image"));
  REQUIRE((schemas[0][1] == "ros2msg"));
  REQUIRE((schemas[0][2].find("uint32 height") != std::string::npos));

  const auto channels = Rows(*session.Query(
      "SELECT topic, message_encoding, metadata FROM mcap_channels('" + path + "')"));
  REQUIRE((channels.size() == 1));
  REQUIRE((channels[0][0] == "/cam_0/image_raw"));
  REQUIRE((channels[0][1] == "cdr"));
  REQUIRE((channels[0][2].find("frame_id") != std::string::npos));
  REQUIRE((channels[0][2].find("cam_0") != std::string::npos));

  const auto messages = Rows(*session.Query(
      "SELECT sequence, log_time_ns, publish_time_ns, octet_length(data) FROM mcap_messages('" +
      path + "') ORDER BY sequence"));
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0][0] == "40"));
  REQUIRE((messages[0][1] == "2000000000"));
  REQUIRE((messages[0][2] == "1500000000"));
  REQUIRE((messages[0][3] == "8"));
  REQUIRE((messages[1][0] == "41"));
}

namespace {

std::string ImagePayload(uint32_t width, uint32_t height) {
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  cdr.U32(height);
  cdr.U32(width);
  cdr.String("mono8");
  cdr.Bool(false);
  cdr.U32(width);
  cdr.Bytes(std::string(static_cast<size_t>(width) * height, '\x7f'));
  return cdr.Payload();
}

struct CompressedImageFields {
  std::string format;
  std::string bytes;
};

std::string CompressedImagePayload(const CompressedImageFields& fields) {
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  cdr.String(fields.format);
  cdr.Bytes(fields.bytes);
  return cdr.Payload();
}

std::string PoseStampedPayload() {
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  for (int axis = 0; axis < 3; axis++) {
    cdr.F64(0.0);
  }
  for (int axis = 0; axis < 4; axis++) {
    cdr.F64(axis == 3 ? 1.0 : 0.0);
  }
  return cdr.Payload();
}

void WritePoseFamilyEpisode(const std::string& path) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  const std::array<std::string, 2> topics = {"/pose/left", "/pose/right"};
  const std::array<int, 2> poses = {2, 3};
  int64_t log_time = 2000000000LL;
  messages.reserve(poses[0] + poses[1]);
  for (int topic = 0; topic < 2; topic++) {
    for (int index = 0; index < std::span(poses)[topic]; index++) {
      messages.push_back(
          SchemaMessage({"geometry_msgs/msg/PoseStamped", "geometry_msgs/Pose pose\n"},
                        {std::span(topics)[topic], log_time++, PoseStampedPayload()}));
    }
  }
  WriteMcapFile(path, messages);
}

void WriteImageFamiliesEpisode(const std::string& path) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  const std::array<std::string, 2> topics = {"/cam_0/image_raw", "/cam_1/image_raw"};
  const std::array<int, 2> frames = {3, 2};
  const size_t frame_total = static_cast<size_t>(frames[0]) + static_cast<size_t>(frames[1]);
  int64_t log_time = 1000000000LL;
  messages.reserve(2 * frame_total);
  for (const bool compressed : {false, true}) {
    for (int topic = 0; topic < 2; topic++) {
      for (int index = 0; index < std::span(frames)[topic]; index++) {
        messages.push_back(SchemaMessage(
            {.name = compressed ? "sensor_msgs/msg/CompressedImage" : "sensor_msgs/msg/Image",
             .data =
                 compressed ? "string format\nuint8[] data\n" : "uint32 height\nuint32 width\n"},
            {.topic =
                 compressed ? std::span(topics)[topic] + "/compressed" : std::span(topics)[topic],
             .log_time_ns = log_time++,
             .data = compressed
                         ? CompressedImagePayload({.format = "jpeg", .bytes = std::string(4, 'x')})
                         : ImagePayload(2, 2)}));
      }
    }
  }
  WriteMcapFile(path, messages);
}

std::vector<std::vector<std::string>> FamilyIndices(duckdb::Connection& session,
                                                    const std::string& table,
                                                    const std::string& path) {
  auto result = session.Query("SELECT source_topic, image_index, sample_index FROM " + table +
                              "('" + path + "') ORDER BY source_topic, image_index");
  if (result->HasError()) {
    throw std::runtime_error(result->GetError());
  }
  return Rows(*result);
}

}

namespace {

void VerifyImageFamilyIndices(duckdb::Connection& session, const std::string& path) {
  const auto images = FamilyIndices(session, "mcap_images", path);
  REQUIRE((images.size() == 5));
  REQUIRE((images[0][0] == "/cam_0/image_raw"));
  REQUIRE((images[0][1] == "0"));
  REQUIRE((images[1][1] == "1"));
  REQUIRE((images[2][1] == "2"));
  REQUIRE((images[3][0] == "/cam_1/image_raw"));
  REQUIRE((images[3][1] == "0"));
  REQUIRE((images[4][1] == "1"));
  for (const auto& row : images) {
    INFO(row[0]);
    REQUIRE((row[1] == row[2]));
  }
}

void VerifyCompressedImageFamilyIndices(duckdb::Connection& session, const std::string& path) {
  const auto compressed = FamilyIndices(session, "mcap_compressed_images", path);
  REQUIRE((compressed.size() == 5));
  REQUIRE((compressed[0][0] == "/cam_0/image_raw/compressed"));
  REQUIRE((compressed[0][1] == "0"));
  REQUIRE((compressed[2][1] == "2"));
  REQUIRE((compressed[3][0] == "/cam_1/image_raw/compressed"));
  REQUIRE((compressed[3][1] == "0"));
  for (const auto& row : compressed) {
    REQUIRE((row[1] == row[2]));
  }
}

}

TEST_CASE("an image family numbers the frames of each topic from zero", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_families.mcap");
  WriteImageFamiliesEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  VerifyImageFamilyIndices(session, path);
  VerifyCompressedImageFamilyIndices(session, path);
}

TEST_CASE("a pose family numbers the poses of each topic from zero", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_pose_family.mcap");
  WritePoseFamilyEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  auto result = session.Query("SELECT source_topic, pose_index, sample_index FROM mcap_poses('" +
                              path + "') ORDER BY source_topic, pose_index");
  if (result->HasError()) {
    throw std::runtime_error(result->GetError());
  }
  const auto rows = Rows(*result);
  REQUIRE((rows.size() == 5));
  REQUIRE((rows[0][0] == "/pose/left"));
  REQUIRE((rows[0][1] == "0"));
  REQUIRE((rows[1][1] == "1"));
  REQUIRE((rows[2][0] == "/pose/right"));
  REQUIRE((rows[2][1] == "0"));
  REQUIRE((rows[3][1] == "1"));
  REQUIRE((rows[4][1] == "2"));
  for (const auto& row : rows) {
    REQUIRE((row[1] == row[2]));
  }
}

TEST_CASE("the video encoder writes the timestamp and the frame id a track reads back",
          "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  auto result = session.Query(
      "SELECT encode_compressed_video('h264', unhex('00000001'), 1793072517411822754, 'cam_0')");
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  const auto encoded_value = SingleValue(*result);
  const auto encoded = duckdb::StringValue::Get(encoded_value);
  const auto video = duckdb::hyleon::functions::mcap::DecodeCompressedVideo(encoded);
  REQUIRE(video.has_timestamp);
  REQUIRE((video.timestamp_ns == 1793072517411822754LL));
  REQUIRE((video.frame_id == "cam_0"));
  REQUIRE((video.format == "h264"));
  REQUIRE((video.data == std::string("\x00\x00\x00\x01", 4)));
}

TEST_CASE("a frame carries a compressed video header timestamp before 1970 as a negative BIGINT",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_negative_frame_time.mcap");
  duckdb::hyleon::functions::mcap::McapMessage message;
  message.topic = "/cam_0/compressed";
  message.schema_name = "foxglove.CompressedVideo";
  message.schema_encoding = "protobuf";
  message.message_encoding = "protobuf";
  message.log_time_ns = 1000000000LL;
  message.sequence = 0;
  message.sequence_set = true;
  message.data = duckdb::hyleon::functions::mcap::EncodeCompressedVideo(
      {.format = "h264", .data = H264Frame(true)}, -1500000000LL, "cam_0");
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap({message}, "ros2", "hyleon"));

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query("SELECT frame_time_ns FROM mcap_video_frames('" + path + "', 20)");
  REQUIRE((!result->HasError()));
  const auto rows = Rows(*result);
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][0] == "-1500000000"));
}

TEST_CASE("the two argument video encoder keeps the payload it always wrote", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  auto result = session.Query("SELECT encode_compressed_video('h264', unhex('00000001'))");
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  const auto encoded_value = SingleValue(*result);
  const auto encoded = duckdb::StringValue::Get(encoded_value);
  REQUIRE((encoded == std::string("\x1a\x04\x00\x00\x00\x01\x22\x04h264", 12)));
  const auto video = duckdb::hyleon::functions::mcap::DecodeCompressedVideo(encoded);
  REQUIRE(!video.has_timestamp);
  REQUIRE(video.frame_id.empty());
  REQUIRE((video.format == "h264"));
  REQUIRE((video.data == std::string("\x00\x00\x00\x01", 4)));
}

TEST_CASE("a compressed video field key wider than 64 bits keeps no framing", "[mcap_functions]") {
  std::string over_wide(10, static_cast<char>(0x80));
  over_wide.push_back(static_cast<char>(0x1A));
  const auto refused = duckdb::hyleon::functions::mcap::SplitCompressedVideo(over_wide);
  REQUIRE(refused.prefix.empty());
  REQUIRE(refused.suffix.empty());

  const auto payload =
      duckdb::hyleon::functions::mcap::EncodeCompressedVideo({.format = "h264", .data = "frame"});
  const auto kept = duckdb::hyleon::functions::mcap::SplitCompressedVideo(payload);
  REQUIRE(kept.prefix.empty());
  REQUIRE((kept.suffix == std::string("\x22\x04h264", 6)));
}

TEST_CASE("a compressed video field longer than the payload keeps no framing", "[mcap_functions]") {
  std::string oversize;
  oversize.push_back(static_cast<char>(0x12));
  oversize.push_back(static_cast<char>(0x05));
  oversize.append("ab");

  const auto refused = duckdb::hyleon::functions::mcap::SplitCompressedVideo(oversize);
  REQUIRE(refused.prefix.empty());
  REQUIRE(refused.suffix.empty());

  std::string truncated_length;
  truncated_length.push_back(static_cast<char>(0x12));
  truncated_length.push_back(static_cast<char>(0x80));
  const auto cut = duckdb::hyleon::functions::mcap::SplitCompressedVideo(truncated_length);
  REQUIRE(cut.prefix.empty());
  REQUIRE(cut.suffix.empty());

  std::string past_the_end;
  past_the_end.push_back(static_cast<char>(0x0A));
  past_the_end.push_back(static_cast<char>(0x02));
  past_the_end.append("ab");
  past_the_end.push_back(static_cast<char>(0x0A));
  past_the_end.push_back(static_cast<char>(0x40));
  past_the_end.append("cd");
  REQUIRE(duckdb::hyleon::functions::mcap::SplitCompressedVideo(past_the_end).prefix.empty());

  const auto payload =
      duckdb::hyleon::functions::mcap::EncodeCompressedVideo({.format = "h264", .data = "frame"});
  const auto kept = duckdb::hyleon::functions::mcap::SplitCompressedVideo(payload);
  REQUIRE(kept.prefix.empty());
  REQUIRE((kept.suffix == std::string("\x22\x04h264", 6)));
}

namespace {

void RequireWideGops(duckdb::Connection& session, const std::string& path) {
  auto wide = session.Query(
      "SELECT gop_index, first_frame_index, frame_count, starts_with_keyframe "
      "FROM mcap_video_gops('" +
      path + "', 20) ORDER BY gop_index");
  REQUIRE((!wide->HasError()));
  const auto wide_rows = Rows(*wide);
  REQUIRE((wide_rows.size() == 3));
  REQUIRE((wide_rows[0][0] == "0"));
  REQUIRE((wide_rows[0][1] == "0"));
  REQUIRE((wide_rows[0][2] == "3"));
  REQUIRE((wide_rows[0][3] == "true"));
  REQUIRE((wide_rows[1][1] == "3"));
  REQUIRE((wide_rows[1][2] == "4"));
  REQUIRE((wide_rows[2][1] == "7"));
  REQUIRE((wide_rows[2][2] == "1"));
}

void RequireSingleFrameGopRow(const std::vector<std::string>& row, size_t index) {
  REQUIRE((row[0] == std::to_string(index)));
  REQUIRE((row[1] == std::to_string(index)));
  REQUIRE((row[2] == "1"));
  REQUIRE((row[3] == ((index == 0 || index == 3 || index == 7) ? "true" : "false")));
}

void RequireSingleFrameGopRows(const std::vector<std::vector<std::string>>& single_rows) {
  REQUIRE((single_rows.size() == 8));
  for (size_t index = 0; index < single_rows.size(); index++) {
    RequireSingleFrameGopRow(single_rows[index], index);
  }
}

void RequireSingleFrameGops(duckdb::Connection& session, const std::string& path) {
  auto single = session.Query(
      "SELECT gop_index, first_frame_index, frame_count, "
      "starts_with_keyframe FROM mcap_video_gops('" +
      path + "', 1) ORDER BY gop_index");
  REQUIRE((!single->HasError()));
  RequireSingleFrameGopRows(Rows(*single));
}

void RequireSingleFrameGopFrames(duckdb::Connection& session, const std::string& path) {
  auto frames = session.Query(
      "SELECT frame_index, gop_index, frame_index_in_gop "
      "FROM mcap_video_frames('" +
      path + "', 1) ORDER BY frame_index");
  REQUIRE((!frames->HasError()));
  const auto frame_rows = Rows(*frames);
  REQUIRE((frame_rows.size() == 8));
  for (size_t index = 0; index < frame_rows.size(); index++) {
    REQUIRE((frame_rows[index][0] == std::to_string(index)));
    REQUIRE((frame_rows[index][1] == std::to_string(index)));
    REQUIRE((frame_rows[index][2] == "0"));
  }
}

void RequireTwoFrameGopFrames(duckdb::Connection& session, const std::string& path) {
  auto capped = session.Query(
      "SELECT frame_index, gop_index, frame_index_in_gop "
      "FROM mcap_video_frames('" +
      path + "', 2) ORDER BY frame_index");
  REQUIRE((!capped->HasError()));
  const auto capped_rows = Rows(*capped);
  REQUIRE((capped_rows.size() == 8));
  const std::array<int32_t, 8> gop_indexes = {0, 0, 1, 2, 2, 3, 3, 4};
  const std::array<int32_t, 8> indexes_in_gop = {0, 1, 0, 0, 1, 0, 1, 0};
  for (size_t index = 0; index < capped_rows.size(); index++) {
    REQUIRE((capped_rows[index][1] == std::to_string(std::span(gop_indexes)[index])));
    REQUIRE((capped_rows[index][2] == std::to_string(std::span(indexes_in_gop)[index])));
  }
}

}

TEST_CASE("the requested gop size caps the gop tables", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_gops.mcap");
  WriteSampleVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  RequireWideGops(session, path);
  RequireSingleFrameGops(session, path);
  RequireSingleFrameGopFrames(session, path);
  RequireTwoFrameGopFrames(session, path);
}

size_t QueryRowCount(duckdb::Connection& session, const std::string& table_expression) {
  auto result = session.Query("SELECT source_topic FROM " + table_expression);
  if (result->HasError()) {
    throw std::runtime_error(result->GetError());
  }
  return Rows(*result).size();
}

void RequireNegativeWindowFrames(duckdb::Connection& session, const std::string& frames) {
  REQUIRE((QueryRowCount(session, frames) == 8));
  REQUIRE((QueryRowCount(session, frames + " WHERE mcap_log_time_ns >= -1") == 8));
  REQUIRE((QueryRowCount(session, frames + " WHERE mcap_log_time_ns > -2") == 8));
  REQUIRE(
      (QueryRowCount(session, frames + " WHERE mcap_log_time_ns BETWEEN -5 AND 1000000002") == 3));
  REQUIRE((QueryRowCount(session, frames + " WHERE mcap_log_time_ns BETWEEN -5 AND 5") == 0));
  REQUIRE((QueryRowCount(session, frames + " WHERE mcap_log_time_ns < 1000000003") == 3));
}

void RequireNegativeWindowGops(duckdb::Connection& session, const std::string& gops) {
  REQUIRE((QueryRowCount(session, gops) == 3));
  REQUIRE((QueryRowCount(session, gops + " WHERE gop_start_time_ns >= -1") == 3));
  REQUIRE(
      (QueryRowCount(session, gops + " WHERE gop_start_time_ns BETWEEN -5 AND 1000000002") == 1));
}

void RequireNegativeWindowUnits(duckdb::Connection& session, const std::string& units) {
  REQUIRE((QueryRowCount(session, units) == 8));
  REQUIRE((QueryRowCount(session, units + " WHERE log_time_ns >= -1") == 8));
}

void RequireNegativeWindowImages(duckdb::Connection& session, const std::string& images) {
  REQUIRE((QueryRowCount(session, images) == 5));
  REQUIRE((QueryRowCount(session, images + " WHERE log_time_ns >= -1") == 5));
}

TEST_CASE("a negative time constant keeps the rows of the video and image tables",
          "[mcap_functions]") {
  const ScratchPath video_path("/tmp/hyleon_mcap_negative_video_window.mcap");
  const ScratchPath image_path("/tmp/hyleon_mcap_negative_image_window.mcap");
  WriteSampleVideoEpisode(video_path);
  WriteImageFamiliesEpisode(image_path);

  duckdb::DuckDB engine(nullptr);
  engine.LoadStaticExtension<duckdb::HyleonExtension>();
  duckdb::Connection session(engine);

  const std::string frames = "mcap_video_frames('" + video_path + "', 20)";
  const std::string gops = "mcap_video_gops('" + video_path + "', 20)";
  const std::string units = "mcap_access_units('" + video_path + "')";
  const std::string images = "mcap_images('" + image_path + "')";

  RequireNegativeWindowFrames(session, frames);
  RequireNegativeWindowGops(session, gops);
  RequireNegativeWindowUnits(session, units);
  RequireNegativeWindowImages(session, images);

  video_path.Remove();
}

TEST_CASE("the gop size argument is required by the video table signatures", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_default_gop.mcap");
  WriteSampleVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  for (const std::string function : {"mcap_video_gops", "mcap_video_frames"}) {
    auto implicit = session.Query("SELECT * FROM " + function + "('" + path + "')");
    REQUIRE((implicit->HasError()));
    REQUIRE((implicit->GetError().find("No function matches the given name") != std::string::npos));

    auto twenty = session.Query("SELECT count(*) FROM " + function + "('" + path + "', 20)");
    REQUIRE((!twenty->HasError()));
    auto omitted_gop =
        session.Query("SELECT count(*) FROM " + function + "('" + path + "', NULL::INTEGER)");
    if (omitted_gop->HasError()) {
      Rows(*omitted_gop);
    }
    REQUIRE((!omitted_gop->HasError()));
    REQUIRE((Rows(*omitted_gop) == Rows(*twenty)));
  }
}

TEST_CASE("a gop size below one is refused by both video tables", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_rejected_gop.mcap");
  WriteSampleVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  for (const std::string function : {"mcap_video_gops", "mcap_video_frames"}) {
    for (const std::string gop_frames : {"0", "-5"}) {
      std::string sql = "SELECT * FROM ";
      sql += function;
      sql += "('";
      sql += path;
      sql += "', ";
      sql += gop_frames;
      sql += ")";
      auto result = session.Query(sql);
      if (!result->HasError()) {
        Rows(*result);
      }
      REQUIRE((result->HasError()));
      std::string expected = "gop_frames must be at least 1, ";
      expected += gop_frames;
      expected += " given";
      REQUIRE((result->GetError().find(expected) != std::string::npos));
    }
  }
}

TEST_CASE("a read after the container is rewritten sees the new summary and chunks",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_rewrite_reread.mcap");
  WriteSampleEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto before = Rows(*session.Query("SELECT count(*) FROM mcap_messages('" + path + "')"));
  REQUIRE((before[0][0] == "3"));
  const auto before_topics =
      Rows(*session.Query("SELECT topic FROM mcap_topics('" + path + "') ORDER BY topic"));
  REQUIRE((before_topics.size() == 2));

  auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_2/image_raw', 4000000000, 'rewritten'::BLOB), "
      "('/cam_3/image_raw', 4000000001, 'rewritten'::BLOB)) t(topic, t_ns, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'sensor_msgs/msg/Image', MESSAGE_ENCODING 'json')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto after = Rows(*session.Query("SELECT count(*) FROM mcap_messages('" + path + "')"));
  REQUIRE((after[0][0] == "2"));
  const auto topics = Rows(*session.Query("SELECT topic, message_count FROM mcap_topics('" + path +
                                          "') ORDER BY topic"));
  REQUIRE((topics.size() == 2));
  REQUIRE((topics[0][0] == "/cam_2/image_raw"));
  REQUIRE((topics[1][0] == "/cam_3/image_raw"));
  REQUIRE((topics[1][1] == "1"));
  const auto rows =
      Rows(*session.Query("SELECT count(*) FROM mcap_messages('" + path +
                          "') WHERE topic = '/cam_3/image_raw' AND data = 'rewritten'::BLOB"));
  REQUIRE((rows[0][0] == "1"));
}

TEST_CASE("an invalidated summary cache serves the channels the file carries now",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_summary_invalidation.mcap");
  WriteSampleEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto before =
      Rows(*session.Query("SELECT topic FROM mcap_topics('" + path + "') ORDER BY topic"));
  REQUIRE((before.size() == 2));

  const std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages = {
      SchemaMessage({.name = "sensor_msgs/msg/Image", .data = "", .message_encoding = "json"},
                    {"/cam_9/image_raw", 5000000000LL, "replacement"})};
  WriteMcapFile(path, messages);
  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;
  duckdb::hyleon::functions::mcap::InvalidateMcapObjectCaches(location);

  const auto after =
      Rows(*session.Query("SELECT topic FROM mcap_topics('" + path + "') ORDER BY topic"));
  REQUIRE((after.size() == 1));
  REQUIRE((after[0][0] == "/cam_9/image_raw"));
}

TEST_CASE("sessions with different cache budgets read the same episode", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_cache_budget.mcap");
  WriteSampleEpisode(path);

  EngineFixture fixture;
  duckdb::Connection small(fixture.Engine());
  duckdb::Connection large(fixture.Engine());
  REQUIRE((!small.Query("SET mcap_chunk_cache_bytes = 4096")->HasError()));
  REQUIRE((!large.Query("SET mcap_chunk_cache_bytes = 1048576")->HasError()));

  for (int round = 0; round < 3; round++) {
    const auto small_rows =
        Rows(*small.Query("SELECT count(*) FROM mcap_messages('" + path + "')"));
    REQUIRE((small_rows[0][0] == "3"));
    const auto large_rows =
        Rows(*large.Query("SELECT count(*) FROM mcap_messages('" + path + "')"));
    REQUIRE((large_rows[0][0] == "3"));
  }
  REQUIRE((duckdb::hyleon::functions::mcap::ChunkCache::Get().Budget() == 1048576));
  duckdb::hyleon::functions::mcap::ChunkCache::Get().SetLimit(0);
}

namespace {

constexpr size_t kStreamedMessageCount = static_cast<size_t>(STANDARD_VECTOR_SIZE) * 3 + 5;

void WriteSummarylessStreamEpisode(const std::string& path, size_t message_count) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(message_count);
  for (size_t index = 0; index < message_count; index++) {
    messages.push_back(SchemaMessage(
        {.name = "sensor_msgs/msg/Image", .data = "uint32 height\n", .message_encoding = "json"},
        {.topic = index % 2 == 0 ? "/cam_0/image_raw" : "/cam_1/image_raw",
         .log_time_ns = 1000000000LL + static_cast<int64_t>(index),
         .data = std::string(16, 'a'),
         .sequence = static_cast<uint32_t>(index),
         .sequence_set = true}));
  }
  WriteBytes(path, WithoutSummaryPointer(
                       duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon")));
}

void RequireStreamedSample(duckdb::Connection& session, const std::string& path) {
  const auto sample = Rows(*session.Query(
      "SELECT channel_id, topic, sequence, log_time_ns, octet_length(data), chunk_offset "
      "FROM mcap_messages('" +
      path + "') WHERE sequence = 17"));
  REQUIRE((sample.size() == 1));
  REQUIRE((sample[0][0] == "2"));
  REQUIRE((sample[0][1] == "/cam_1/image_raw"));
  REQUIRE((sample[0][2] == "17"));
  REQUIRE((sample[0][3] == "1000000017"));
  REQUIRE((sample[0][4] == "16"));
  REQUIRE((sample[0][5] == "NULL"));

  const auto unordered = Rows(*session.Query(
      "SELECT count(*) FROM (SELECT byte_offset, lag(byte_offset) OVER (ORDER BY sequence) AS "
      "previous FROM mcap_messages('" +
      path + "')) WHERE previous IS NOT NULL AND byte_offset <= previous"));
  REQUIRE((unordered[0][0] == "0"));
}

}

void RequireStreamedChannels(duckdb::Connection& session, const std::string& path) {
  const auto schemas = Rows(*session.Query("SELECT count(*) FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas[0][0] == "1"));
  const auto channels = Rows(*session.Query(
      "SELECT DISTINCT channel_id, topic FROM mcap_channels('" + path + "') ORDER BY channel_id"));
  REQUIRE((channels.size() == 2));
  REQUIRE((channels[0][1] == "/cam_0/image_raw"));
  REQUIRE((channels[1][1] == "/cam_1/image_raw"));
}

void RequireStreamedTotals(duckdb::Connection& session, const std::string& path) {
  const auto totals =
      Rows(*session.Query("SELECT count(*), min(sequence), max(sequence), count(DISTINCT topic), "
                          "sum(octet_length(data)) FROM mcap_messages('" +
                          path + "')"));
  REQUIRE((totals[0][0] == std::to_string(kStreamedMessageCount)));
  REQUIRE((totals[0][1] == "0"));
  REQUIRE((totals[0][2] == std::to_string(kStreamedMessageCount - 1)));
  REQUIRE((totals[0][3] == "2"));
  REQUIRE((totals[0][4] == std::to_string(kStreamedMessageCount * 16)));
}

void RequireStreamedBatches(duckdb::Connection& session, const std::string& path) {
  auto result = session.Query("SELECT sequence FROM mcap_messages('" + path + "')");
  REQUIRE((!result->HasError()));
  size_t chunks = 0;
  size_t rows = 0;
  while (auto chunk = result->Fetch()) {
    chunks++;
    rows += chunk->size();
  }
  REQUIRE((rows == kStreamedMessageCount));
  REQUIRE((chunks > 1));
}

TEST_CASE("a chunkless container without a summary streams every message in batches",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_summaryless_stream.mcap");
  WriteSummarylessStreamEpisode(path, kStreamedMessageCount);

  EngineFixture fixture;
  auto& session = fixture.Session();

  RequireStreamedChannels(session, path);
  RequireStreamedTotals(session, path);
  RequireStreamedSample(session, path);
  RequireStreamedBatches(session, path);
}

namespace {

constexpr size_t kLargeSchemaBytes = (1ULL << 20U) + 8192ULL;

std::string LargeSchemaData() {
  std::string data = "SCHEMA01";
  data.append(kLargeSchemaBytes, 'q');
  data.append("TAILDATA");
  return data;
}

std::string WindowedSummarylessContainer() {
  const auto schema_data = LargeSchemaData();
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  auto message = ImageMessage({.log_time_ns = 1000000000LL, .data = ImagePayload(2048, 1024)});
  message.schema_data = schema_data;
  messages.push_back(std::move(message));
  return WithoutSummaryPointer(
      duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon"));
}

std::string SummaryWithoutSchemaContainer() {
  std::string out = ::hyleon::testing::ContainerStart("ros2", "hyleon");
  std::string schema;
  ::hyleon::testing::PutU16(schema, 1);
  ::hyleon::testing::PutString(schema, "sensor_msgs/msg/Image");
  ::hyleon::testing::PutString(schema, "ros2msg");
  ::hyleon::testing::PutString(schema, LargeSchemaData());
  ::hyleon::testing::PutRecord(out, 0x03, schema);

  std::string channel;
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/image_raw");
  ::hyleon::testing::PutString(channel, "cdr");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);

  const auto summary_start = out.size();
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  std::string statistics;
  ::hyleon::testing::PutU64(statistics, 0);
  ::hyleon::testing::PutU16(statistics, 1);
  ::hyleon::testing::PutU32(statistics, 1);
  ::hyleon::testing::PutU32(statistics, 0);
  ::hyleon::testing::PutU32(statistics, 0);
  ::hyleon::testing::PutU32(statistics, 0);
  ::hyleon::testing::PutU64(statistics, 0);
  ::hyleon::testing::PutU64(statistics, 0);
  ::hyleon::testing::PutU32(statistics, 0);
  ::hyleon::testing::PutRecord(out, 0x0b, statistics);
  ::hyleon::testing::ContainerEnd(out, summary_start);
  return out;
}

}

TEST_CASE("a summaryless container reads schemas, channels and images across window boundaries",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_summaryless_windows.mcap");
  const auto container = WindowedSummarylessContainer();
  REQUIRE((container.size() > 2 * duckdb::hyleon::functions::mcap::kMcapRecordWindowBytes));
  WriteBytes(path, container);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto schema_bytes = std::to_string(kLargeSchemaBytes + 16);
  const auto schemas = Rows(*session.Query(
      "SELECT name, encoding, data_bytes, octet_length(data) FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas.size() == 1));
  REQUIRE((schemas[0][0] == "sensor_msgs/msg/Image"));
  REQUIRE((schemas[0][1] == "ros2msg"));
  REQUIRE((schemas[0][2] == schema_bytes));
  REQUIRE((schemas[0][3] == schema_bytes));

  const auto edges = Rows(*session.Query(
      "SELECT blob_slice(data, 0, 8) = unhex('534348454D413031'), "
      "blob_slice(data, data_bytes - 8, 8) = unhex('5441494C44415441') FROM mcap_schemas('" +
      path + "')"));
  REQUIRE((edges.size() == 1));
  REQUIRE((edges[0][0] == "true"));
  REQUIRE((edges[0][1] == "true"));

  const auto channels = Rows(*session.Query(
      "SELECT count(DISTINCT channel_id), any_value(topic) FROM mcap_channels('" + path + "')"));
  REQUIRE((channels.size() == 1));
  REQUIRE((channels[0][0] == "1"));
  REQUIRE((channels[0][1] == "/cam_0/image_raw"));

  const auto images = Rows(*session.Query(
      "SELECT source_topic, width, height, data_bytes FROM mcap_images('" + path + "')"));
  REQUIRE((images.size() == 1));
  REQUIRE((images[0][0] == "/cam_0/image_raw"));
  REQUIRE((images[0][1] == "2048"));
  REQUIRE((images[0][2] == "1024"));
  REQUIRE((images[0][3] == std::to_string(2048 * 1024)));
}

TEST_CASE("a summaryless container lists its messages across window boundaries",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_summaryless_window_messages.mcap");
  const auto container = WindowedSummarylessContainer();
  REQUIRE((container.size() > 2 * duckdb::hyleon::functions::mcap::kMcapRecordWindowBytes));
  WriteBytes(path, container);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto totals = Rows(*session.Query(
      "SELECT count(*), min(sequence), sum(octet_length(data)) FROM mcap_messages('" + path +
      "')"));
  REQUIRE((totals.size() == 1));
  CAPTURE(totals[0][0]);
  REQUIRE((totals[0][0] == "1"));
  REQUIRE((totals[0][1] == "0"));
  REQUIRE((totals[0][2] == std::to_string(ImagePayload(2048, 1024).size())));
}

TEST_CASE(
    "a summaryless container lists its video topics when a message carries no Annex-B payload",
    "[mcap_functions]") {
  duckdb::hyleon::functions::mcap::McapMessage const h264 =
      CompressedVideoMessage({"/cam_0/compressed", 1000000000LL, 0, H264Frame(true, 4)});
  duckdb::hyleon::functions::mcap::McapMessage const empty =
      CompressedVideoMessage({"/cam_0/compressed", 1000001000LL, 1, std::string()});
  const std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages = {h264, empty};

  const ScratchPath chunked_path("/tmp/hyleon_mcap_functions_summaryless_empty_video_chunked.mcap");
  WriteBytes(chunked_path, duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon"));
  const ScratchPath summaryless_path("/tmp/hyleon_mcap_functions_summaryless_empty_video.mcap");
  WriteBytes(summaryless_path, WithoutSummaryPointer(duckdb::hyleon::functions::mcap::WriteMcap(
                                   messages, "ros2", "hyleon")));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto expected = Rows(*session.Query("SELECT topic, message_count FROM mcap_topics('" +
                                            chunked_path + "') ORDER BY topic"));
  REQUIRE((expected.size() == 1));
  REQUIRE((expected[0][0] == "/cam_0/compressed"));
  REQUIRE((expected[0][1] == "2"));

  const auto summaryless = Rows(*session.Query("SELECT topic, message_count FROM mcap_topics('" +
                                               summaryless_path + "') ORDER BY topic"));
  REQUIRE((summaryless == expected));
}

TEST_CASE("a summary without schemas still reads them across window boundaries",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_summary_without_schemas.mcap");
  const auto container = SummaryWithoutSchemaContainer();
  REQUIRE((container.size() > duckdb::hyleon::functions::mcap::kMcapRecordWindowBytes));
  WriteBytes(path, container);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto schemas =
      Rows(*session.Query("SELECT name, data_bytes FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas.size() == 1));
  REQUIRE((schemas[0][0] == "sensor_msgs/msg/Image"));
  REQUIRE((schemas[0][1] == std::to_string(kLargeSchemaBytes + 16)));

  const auto edges = Rows(*session.Query(
      "SELECT blob_slice(data, 0, 8) = unhex('534348454D413031'), "
      "blob_slice(data, data_bytes - 8, 8) = unhex('5441494C44415441') FROM mcap_schemas('" +
      path + "')"));
  REQUIRE((edges.size() == 1));
  REQUIRE((edges[0][0] == "true"));
  REQUIRE((edges[0][1] == "true"));
}

std::vector<std::vector<std::string>> RequireWholeChunkedGops(duckdb::Connection& session,
                                                              const std::string& path) {
  const auto all = ChunkedGopRows(session, path, 20, "");
  REQUIRE((all.size() == 3));
  REQUIRE((all[0][1] == "3"));
  REQUIRE((all[1][1] == "4"));
  REQUIRE((all[2][1] == "1"));
  for (const auto& row : all) {
    REQUIRE((row[2] == "true"));
  }
  return all;
}

void RequireChunkedGopsFromFirstFrame(duckdb::Connection& session, const std::string& path,
                                      const std::vector<std::vector<std::string>>& all) {
  const auto opened_on_first_frame =
      ChunkedGopRows(session, path, 20, " WHERE gop_start_time_ns >= 1000000001");
  REQUIRE((opened_on_first_frame == std::vector<std::vector<std::string>>{all[1], all[2]}));

  const auto opened_between_chunks =
      ChunkedGopRows(session, path, 20, " WHERE gop_start_time_ns >= 1000000002");
  REQUIRE((opened_between_chunks == std::vector<std::vector<std::string>>{all[1], all[2]}));

  const auto opened_inside_second_chunk =
      ChunkedGopRows(session, path, 20, " WHERE gop_start_time_ns >= 1000000003");
  REQUIRE((opened_inside_second_chunk == std::vector<std::vector<std::string>>{all[1], all[2]}));
}

void RequireCappedChunkedGops(duckdb::Connection& session, const std::string& path) {
  const auto capped = ChunkedGopRows(session, path, 2, "");
  REQUIRE((capped.size() == 5));
  const auto capped_opened_between_chunks =
      ChunkedGopRows(session, path, 2, " WHERE gop_start_time_ns >= 1000000002");
  REQUIRE((capped_opened_between_chunks ==
           std::vector<std::vector<std::string>>{capped[1], capped[2], capped[3], capped[4]}));
}

TEST_CASE("a window that opens inside a chunked gop keeps the later gops whole",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_chunked_gops_open.mcap");
  WriteChunkedVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto all = RequireWholeChunkedGops(session, path);
  RequireChunkedGopsFromFirstFrame(session, path, all);
  RequireCappedChunkedGops(session, path);
}

namespace {

constexpr const char* kGopWindowOrder = " ORDER BY gop_start_time_ns, source_topic";

struct WindowFilter {
  const char* filter;
  int64_t lower;
  int64_t upper;
};

std::string GopQuery(const std::string& path, const std::string& frames,
                     const WindowFilter* window) {
  std::string sql =
      "SELECT gop_index, first_frame_index, frame_count, gop_start_time_ns, gop_end_time_ns, "
      "starts_with_keyframe, hash(segment_data) FROM mcap_video_gops('";
  sql += path;
  sql += "', ";
  sql += frames;
  sql += ")";
  if (window != nullptr) {
    sql += window->filter;
  }
  sql += kGopWindowOrder;
  return sql;
}

std::vector<std::vector<std::string>> RowsInWindow(
    const std::vector<std::vector<std::string>>& rows, const WindowFilter& window) {
  std::vector<std::vector<std::string>> expected;
  expected.reserve(rows.size());
  for (const auto& row : rows) {
    const auto start = std::stoll(row[3]);
    if (window.lower >= 0 && start < window.lower) {
      continue;
    }
    if (window.upper >= 0 && start > window.upper) {
      continue;
    }
    expected.push_back(row);
  }
  return expected;
}

void RequireWindowRows(duckdb::Connection& session, const std::string& path,
                       const std::string& frames, const WindowFilter& window,
                       const std::vector<std::vector<std::string>>& unpushed) {
  INFO("path " << path << " gop_frames " << frames << " filter " << window.filter);
  const auto pushed = Rows(*session.Query(GopQuery(path, frames, &window)));
  REQUIRE((pushed == RowsInWindow(unpushed, window)));
}

void WriteGopWindowContainers(const ScratchPath& loose, const ScratchPath& chunked,
                              size_t frame_bytes) {
  const std::array<bool, 8> keyframes = {true, false, false, true, false, false, false, true};
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> built;
  built.reserve(keyframes.size());
  for (size_t index = 0; index < keyframes.size(); index++) {
    built.push_back(CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + static_cast<int64_t>(index),
         static_cast<uint32_t>(index), H264Frame(std::span(keyframes)[index], frame_bytes)}));
  }
  WriteBytes(loose, duckdb::hyleon::functions::mcap::WriteMcap(built, "ros2", "hyleon"));
  auto fs = duckdb::FileSystem::CreateLocal();
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(*fs, chunked, {.profile = "ros2", .library = "hyleon"}, false);
  for (const auto& message : built) {
    writer.Write(message);
  }
  writer.Finish();
}

void RequireGopWindowLayout(duckdb::Connection& session, const std::string& loose,
                            const std::string& chunked) {
  const std::array<WindowFilter, 5> windows = {{
      {" WHERE gop_start_time_ns >= 1000000001", 1000000001, -1},
      {" WHERE gop_start_time_ns >= 1000000002", 1000000002, -1},
      {" WHERE gop_start_time_ns >= 1000000003", 1000000003, -1},
      {" WHERE gop_start_time_ns <= 1000000004", -1, 1000000004},
      {" WHERE gop_start_time_ns BETWEEN 1000000002 AND 1000000004", 1000000002, 1000000004},
  }};
  for (const int gop_frames : {20, 2}) {
    const std::string frames = std::to_string(gop_frames);
    const auto unpushed = Rows(*session.Query(GopQuery(loose, frames, nullptr)));
    INFO("chunked " << chunked << " gop_frames " << gop_frames);
    REQUIRE((Rows(*session.Query(GopQuery(chunked, frames, nullptr))) == unpushed));
    for (const auto& window : windows) {
      RequireWindowRows(session, loose, frames, window, unpushed);
      RequireWindowRows(session, chunked, frames, window, unpushed);
    }
  }
}

}

TEST_CASE("a pushed time window keeps every video gop row on every container layout",
          "[mcap_functions]") {
  const ScratchPath chunkless("/tmp/hyleon_mcap_functions_gop_window_chunkless.mcap");
  const ScratchPath chunked_multi("/tmp/hyleon_mcap_functions_gop_window_chunked_multi.mcap");
  const ScratchPath chunkless_single("/tmp/hyleon_mcap_functions_gop_window_chunkless_single.mcap");
  const ScratchPath chunked_single("/tmp/hyleon_mcap_functions_gop_window_chunked_single.mcap");
  WriteGopWindowContainers(chunkless, chunked_multi, 3ULL * 1024ULL * 1024ULL);
  WriteGopWindowContainers(chunkless_single, chunked_single, 4096);

  EngineFixture fixture;
  auto& session = fixture.Session();
  RequireGopWindowLayout(session, chunkless, chunked_multi);
  RequireGopWindowLayout(session, chunkless_single, chunked_single);
}

TEST_CASE("a window that closes inside a chunked gop keeps the crossing gop whole",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_chunked_gops_close.mcap");
  WriteChunkedVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto all = ChunkedGopRows(session, path, 20, "");
  REQUIRE((all.size() == 3));
  REQUIRE((all[1][1] == "4"));

  const auto closed_on_next_start =
      ChunkedGopRows(session, path, 20, " WHERE gop_start_time_ns <= 1000000003");
  REQUIRE((closed_on_next_start == std::vector<std::vector<std::string>>{all[0], all[1]}));

  const auto closed_mid_crossing_gop =
      ChunkedGopRows(session, path, 20, " WHERE gop_start_time_ns <= 1000000005");
  REQUIRE((closed_mid_crossing_gop == std::vector<std::vector<std::string>>{all[0], all[1]}));

  const auto closed_after_crossing_gop =
      ChunkedGopRows(session, path, 20, " WHERE gop_start_time_ns <= 1000000006");
  REQUIRE((closed_after_crossing_gop == std::vector<std::vector<std::string>>{all[0], all[1]}));

  const auto narrow_window = ChunkedGopRows(
      session, path, 20, " WHERE gop_start_time_ns BETWEEN 1000000002 AND 1000000003");
  REQUIRE((narrow_window == std::vector<std::vector<std::string>>{all[1]}));
}

TEST_CASE("a window end waits until every video topic crosses it", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_chunked_gops_topics.mcap");
  WriteInterleavedChunkedVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const std::string select =
      "SELECT source_topic, gop_start_time_ns, frame_count, starts_with_keyframe, "
      "hash(segment_data) FROM mcap_video_gops('" +
      path + "', 20)";
  const auto all = Rows(*session.Query(select + " ORDER BY source_topic, gop_start_time_ns"));
  REQUIRE((all.size() == 5));

  std::vector<std::vector<std::string>> expected;
  for (const auto& row : all) {
    if (std::stoll(row[1]) <= 1000000002) {
      expected.push_back(row);
    }
  }
  REQUIRE((expected.size() == 2));
  REQUIRE((expected[0][2] == "3"));
  REQUIRE((expected[1][2] == "7"));

  const auto windowed = Rows(*session.Query(select + " WHERE gop_start_time_ns <= 1000000002 "
                                                     "ORDER BY source_topic, gop_start_time_ns"));
  REQUIRE((windowed == expected));
}

TEST_CASE("the shared span helper keeps a forward span and refuses one past a BIGINT",
          "[mcap_functions]") {
  using duckdb::hyleon::functions::mcap::McapSpanCount;
  using duckdb::hyleon::functions::mcap::McapSpanEnd;
  using duckdb::hyleon::functions::mcap::McapSpanStart;
  REQUIRE((duckdb::hyleon::functions::mcap::SpanFps(McapSpanCount{3}, McapSpanStart{1000},
                                                    McapSpanEnd{2000}) == 2000000.0));
  REQUIRE((duckdb::hyleon::functions::mcap::SignedDeltaNs(2000, 1000) == -1000));
  REQUIRE((duckdb::hyleon::functions::mcap::SpanFps(McapSpanCount{2}, McapSpanStart{2000},
                                                    McapSpanEnd{1000}) == 0.0));
  const auto beyond = (static_cast<uint64_t>(1) << 63U) + 1U;
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::SpanFps(McapSpanCount{2},
                                                             McapSpanStart{beyond}, McapSpanEnd{1}),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::SpanFps(McapSpanCount{2}, McapSpanStart{0},
                                                             McapSpanEnd{beyond}),
                    duckdb::InvalidInputException);
  REQUIRE((duckdb::hyleon::functions::mcap::SpanFps(McapSpanCount{1}, McapSpanStart{0},
                                                    McapSpanEnd{1000}) == 0.0));
}

TEST_CASE("a prepared mcap table function rebinds after the episode changes", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_prepared_repro.mcap");
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap(ImageMessages(), "ros2", "hyleon"));
  EngineFixture fixture;
  auto& session = fixture.Session();
  auto prepared = session.Prepare("SELECT topic FROM mcap_topics('" + path + "') ORDER BY topic");
  REQUIRE(!prepared->HasError());
  const auto first_rows = Rows(*prepared->Execute());
  REQUIRE((first_rows.size() == 2));
  REQUIRE((first_rows[0][0] == "/cam_0/image_raw"));

  std::vector<duckdb::hyleon::functions::mcap::McapMessage> one;
  one.push_back(ImageMessage(
      {.topic = "/cam_5/replace", .log_time_ns = 1000000000LL, .data = std::string(16, 'z')}));
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap(one, "ros2", "hyleon"));
  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;
  duckdb::hyleon::functions::mcap::InvalidateMcapObjectCaches(location);
  const auto second_rows = Rows(*prepared->Execute());
  REQUIRE((second_rows.size() == 1));
  REQUIRE((second_rows[0][0] == "/cam_5/replace"));
}

namespace {

std::string OversizeGeometryImagePayload(uint32_t width, uint32_t height, uint32_t step) {
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  cdr.U32(height);
  cdr.U32(width);
  cdr.String("mono8");
  cdr.Bool(false);
  cdr.U32(step);
  cdr.Bytes(std::string(16, '\x7f'));
  return cdr.Payload();
}

std::string OversizeGeometryCameraInfoPayload(uint32_t width, uint32_t height) {
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  cdr.U32(height);
  cdr.U32(width);
  cdr.String("plumb_bob");
  cdr.U32(0);
  for (int index = 0; index < 30; index++) {
    cdr.F64(0);
  }
  return cdr.Payload();
}

}

TEST_CASE("image and camera info geometry that overflows INTEGER is refused", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  SECTION("an image width, height or step above INT32_MAX is refused") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_oversize_image.mcap");
    WriteMcapFile(
        path, {::hyleon::testing::ImageMessage(
                  {.topic = "/cam_0/image_raw",
                   .log_time_ns = 1000000000LL,
                   .data = OversizeGeometryImagePayload(4294967295U, 4294967295U, 4294967295U)})});
    auto result = session.Query("SELECT width, height, step FROM mcap_images('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE(
        (result->GetError().find("an image width on topic \"/cam_0/image_raw\" is 4294967295") !=
         std::string::npos));
  }

  SECTION("a camera info width or height above INT32_MAX is refused") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_oversize_camera_info.mcap");
    WriteMcapFile(
        path, {SchemaMessage(
                  {.name = "sensor_msgs/msg/CameraInfo", .data = "uint32 height\nuint32 width\n"},
                  {.topic = "/cam_0/camera_info",
                   .log_time_ns = 1000000000LL,
                   .data = OversizeGeometryCameraInfoPayload(4294967295U, 4294967295U)})});
    auto result = session.Query("SELECT width, height FROM mcap_camera_infos('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find(
                 "a camera info width on topic \"/cam_0/camera_info\" is 4294967295") !=
             std::string::npos));
  }
}

namespace {

std::string ChunkedVideoContainerWithPublishTimes(uint64_t log_time_ns, uint64_t publish_time_ns) {
  constexpr uint16_t channel_id = 1;
  auto out = ::hyleon::testing::ContainerStart("ros2", "hand-crafted");
  std::string schema;
  ::hyleon::testing::PutU16(schema, 1);
  ::hyleon::testing::PutString(schema, "foxglove.CompressedVideo");
  ::hyleon::testing::PutString(schema, "protobuf");
  ::hyleon::testing::PutU32(schema, 0);
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  std::string channel;
  ::hyleon::testing::PutU16(channel, channel_id);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/compressed");
  ::hyleon::testing::PutString(channel, "protobuf");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  std::string message;
  ::hyleon::testing::PutU16(message, channel_id);
  ::hyleon::testing::PutU32(message, 0);
  ::hyleon::testing::PutU64(message, log_time_ns);
  ::hyleon::testing::PutU64(message, publish_time_ns);
  message.append(duckdb::hyleon::functions::mcap::EncodeCompressedVideo(
      {.format = "h264", .data = H264Frame(true)}));
  std::string records;
  ::hyleon::testing::PutRecord(records, 0x05, message);
  const auto chunk_start_offset = static_cast<uint64_t>(out.size());
  std::string chunk_payload;
  ::hyleon::testing::PutU64(chunk_payload, log_time_ns);
  ::hyleon::testing::PutU64(chunk_payload, log_time_ns);
  ::hyleon::testing::PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
  ::hyleon::testing::PutU32(chunk_payload, 0);
  ::hyleon::testing::PutString(chunk_payload, "");
  ::hyleon::testing::PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
  chunk_payload.append(records);
  ::hyleon::testing::PutRecord(out, 0x06, chunk_payload);
  const auto chunk_length = static_cast<uint64_t>(out.size()) - chunk_start_offset;
  std::string chunk_index;
  ::hyleon::testing::PutU64(chunk_index, log_time_ns);
  ::hyleon::testing::PutU64(chunk_index, log_time_ns);
  ::hyleon::testing::PutU64(chunk_index, chunk_start_offset);
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  std::string channel_offsets;
  ::hyleon::testing::PutU16(channel_offsets, channel_id);
  ::hyleon::testing::PutU64(channel_offsets, 0);
  ::hyleon::testing::PutU32(chunk_index, static_cast<uint32_t>(channel_offsets.size()));
  chunk_index.append(channel_offsets);
  ::hyleon::testing::PutU64(chunk_index, 0);
  ::hyleon::testing::PutString(chunk_index, "");
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  ::hyleon::testing::PutRecord(out, 0x0F, "");
  const auto summary_start = static_cast<uint64_t>(out.size());
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  ::hyleon::testing::PutRecord(out, 0x08, chunk_index);
  ::hyleon::testing::ContainerEnd(out, summary_start);
  return out;
}

}

TEST_CASE("mcap_video_frames refuses a publish time past a BIGINT", "[mcap_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  SECTION("a publish time past INT64_MAX is refused instead of wrapping negative") {
    const ScratchPath path("/tmp/hyleon_mcap_functions_beyond_publish_time.mcap");
    WriteBytes(path, ChunkedVideoContainerWithPublishTimes(1000000000ULL,
                                                           std::numeric_limits<uint64_t>::max()));
    auto result = session.Query("SELECT frame_index, publish_time_ns FROM mcap_video_frames('" +
                                path + "', 20)");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("9223372036854775807") != std::string::npos));
  }

  SECTION("a publish time at INT64_MAX stays readable") {
    const auto limit = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const ScratchPath path("/tmp/hyleon_mcap_functions_publish_time_limit.mcap");
    WriteBytes(path, ChunkedVideoContainerWithPublishTimes(1000000000ULL, limit));
    const auto rows =
        Rows(*session.Query("SELECT publish_time_ns FROM mcap_video_frames('" + path + "', 20)"));
    REQUIRE((rows.size() == 1));
    REQUIRE((rows[0][0] == std::to_string(std::numeric_limits<int64_t>::max())));
  }
}

namespace {

std::string ImuPayload() {
  CdrWriter cdr;
  cdr.U32(1);
  cdr.U32(2);
  cdr.String("imu_link");
  for (int index = 0; index < 4; index++) {
    cdr.F64(0.1 * (index + 1));
  }
  for (int index = 0; index < 9; index++) {
    cdr.F64(10 + index);
  }
  for (int index = 0; index < 3; index++) {
    cdr.F64(1.5 + index);
  }
  for (int index = 0; index < 9; index++) {
    cdr.F64(20 + index);
  }
  for (int index = 0; index < 3; index++) {
    cdr.F64(-1.5 - index);
  }
  for (int index = 0; index < 9; index++) {
    cdr.F64(30 + index);
  }
  return cdr.Payload();
}

std::string CameraInfoPayload() {
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  cdr.U32(2);
  cdr.U32(2);
  cdr.String("plumb_bob");
  cdr.U32(0);
  for (int index = 0; index < 30; index++) {
    cdr.F64(0);
  }
  return cdr.Payload();
}

std::vector<std::vector<std::string>> FamilyOrdinals(duckdb::Connection& session,
                                                     const std::string& table,
                                                     const std::string& path,
                                                     const std::string& indices,
                                                     const std::string& filter) {
  auto result = session.Query("SELECT " + indices + ", log_time_ns FROM " + table + "('" + path +
                              "') WHERE log_time_ns >= 0" + filter + " ORDER BY log_time_ns");
  if (result->HasError()) {
    throw std::runtime_error(result->GetError());
  }
  return Rows(*result);
}

}

TEST_CASE("a pushed time window keeps the per-topic ordinals of the video frame tables",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_windowed_video_ordinals.mcap");
  WriteChunkedVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto all_frames =
      Rows(*session.Query("SELECT frame_index, gop_index, frame_index_in_gop, mcap_log_time_ns "
                          "FROM mcap_video_frames('" +
                          path + "', 20) ORDER BY mcap_log_time_ns"));
  const auto windowed_frames = Rows(*session.Query(
      "SELECT frame_index, gop_index, frame_index_in_gop, mcap_log_time_ns FROM "
      "mcap_video_frames('" +
      path + "', 20) WHERE mcap_log_time_ns >= 1000000003 ORDER BY mcap_log_time_ns"));
  REQUIRE((all_frames.size() == 8));
  REQUIRE((windowed_frames.size() == 5));
  for (size_t index = 0; index < windowed_frames.size(); index++) {
    INFO("frame " << index << " all=" << all_frames[3 + index][0] << "/" << all_frames[3 + index][1]
                  << "/" << all_frames[3 + index][2] << " windowed=" << windowed_frames[index][0]
                  << "/" << windowed_frames[index][1] << "/" << windowed_frames[index][2]);
    REQUIRE((windowed_frames[index] == all_frames[3 + index]));
  }

  const auto all_units =
      Rows(*session.Query("SELECT frame_index, log_time_ns FROM mcap_access_units('" + path +
                          "') ORDER BY log_time_ns"));
  const auto windowed_units =
      Rows(*session.Query("SELECT frame_index, log_time_ns FROM mcap_access_units('" + path +
                          "') WHERE log_time_ns >= 1000000003 ORDER BY log_time_ns"));
  REQUIRE((all_units.size() == 8));
  REQUIRE((windowed_units.size() == 5));
  for (size_t index = 0; index < windowed_units.size(); index++) {
    INFO("unit " << index << " all=" << all_units[3 + index][0]
                 << " windowed=" << windowed_units[index][0]);
    REQUIRE((windowed_units[index] == all_units[3 + index]));
  }
}

TEST_CASE("a pushed time window keeps the per-topic ordinals of the family tables",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_windowed_family_ordinals.mcap");
  constexpr size_t kBigBytes = 2ULL * 1024ULL * 1024ULL;
  {
    auto fs = duckdb::FileSystem::CreateLocal();
    duckdb::hyleon::functions::mcap::McapStreamWriter writer;
    writer.Open(*fs, path, {.profile = "ros2", .library = "hyleon"}, false);
    for (int index = 0; index < 6; index++) {
      const auto log_time = 1000000000LL + index;
      writer.Write(
          SchemaMessage({.name = "sensor_msgs/msg/Imu", .data = "uint32 seq\n"},
                        {.topic = "/imu/data", .log_time_ns = log_time, .data = ImuPayload()}));
      writer.Write(SchemaMessage(
          {.name = "sensor_msgs/msg/CameraInfo", .data = "uint32 height\nuint32 width\n"},
          {.topic = "/cam_0/camera_info", .log_time_ns = log_time, .data = CameraInfoPayload()}));
      writer.Write(SchemaMessage(
          {.name = "geometry_msgs/msg/PoseStamped", .data = "geometry_msgs/Pose pose\n"},
          {.topic = "/pose/left", .log_time_ns = log_time, .data = PoseStampedPayload()}));
      writer.Write(
          SchemaMessage({.name = "sensor_msgs/msg/Image", .data = "uint32 height\nuint32 width\n"},
                        {.topic = "/cam_0/image_raw",
                         .log_time_ns = log_time,
                         .data = ImagePayload(kBigBytes, 1)}));
      writer.Write(SchemaMessage(
          {.name = "sensor_msgs/msg/CompressedImage", .data = "string format\nuint8[] data\n"},
          {.topic = "/cam_0/image_raw/compressed",
           .log_time_ns = log_time,
           .data =
               CompressedImagePayload({.format = "jpeg", .bytes = std::string(kBigBytes, 'j')})}));
    }
    writer.Finish();
  }

  EngineFixture fixture;
  auto& session = fixture.Session();

  struct FamilyCase {
    const char* table;
    const char* indices;
  };
  const std::array<FamilyCase, 5> families = {{
      {"mcap_imu_samples", "sample_index"},
      {"mcap_camera_infos", "sample_index"},
      {"mcap_poses", "pose_index, sample_index"},
      {"mcap_images", "image_index, sample_index"},
      {"mcap_compressed_images", "image_index, sample_index"},
  }};
  for (const auto& family : families) {
    INFO("family " << family.table);
    const auto all = FamilyOrdinals(session, family.table, path, family.indices, "");
    REQUIRE((all.size() == 6));
    const auto windowed = FamilyOrdinals(session, family.table, path, family.indices,
                                         " AND log_time_ns >= 1000000003");
    REQUIRE((windowed.size() == 3));
    for (size_t index = 0; index < windowed.size(); index++) {
      INFO("row " << index << " all=" << all[3 + index][0] << " windowed=" << windowed[index][0]);
      REQUIRE((windowed[index] == all[3 + index]));
    }
  }

  SECTION("a summaryless container keeps the same ordinals under a pushed window") {
    const ScratchPath summaryless("/tmp/hyleon_mcap_functions_windowed_family_summaryless.mcap");
    std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
    messages.reserve(6);
    for (int index = 0; index < 6; index++) {
      messages.push_back(
          SchemaMessage({.name = "sensor_msgs/msg/Image", .data = "uint32 height\nuint32 width\n"},
                        {.topic = "/cam_0/image_raw",
                         .log_time_ns = 1000000000LL + index,
                         .data = ImagePayload(4, 2)}));
    }
    WriteBytes(summaryless, WithoutSummaryPointer(duckdb::hyleon::functions::mcap::WriteMcap(
                                messages, "ros2", "hyleon")));
    const auto all =
        FamilyOrdinals(session, "mcap_images", summaryless, "image_index, sample_index", "");
    REQUIRE((all.size() == 6));
    const auto windowed =
        FamilyOrdinals(session, "mcap_images", summaryless, "image_index, sample_index",
                       " AND log_time_ns >= 1000000003");
    REQUIRE((windowed.size() == 3));
    for (size_t index = 0; index < windowed.size(); index++) {
      REQUIRE((windowed[index] == all[3 + index]));
    }
  }
}

TEST_CASE("a pushed time window keeps the per-topic ordinals of the video gop tables",
          "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_windowed_gop_ordinals.mcap");
  WriteChunkedVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();
  const std::string select =
      "SELECT gop_index, first_frame_index, frame_count, gop_start_time_ns, gop_end_time_ns, "
      "starts_with_keyframe, hash(segment_data) FROM mcap_video_gops('" +
      path + "', ";
  const std::string order = " ORDER BY gop_start_time_ns, source_topic";
  const auto all_wide = Rows(*session.Query(select + "20)" + order));
  REQUIRE((all_wide.size() == 3));
  const auto all_capped = Rows(*session.Query(select + "2)" + order));
  REQUIRE((all_capped.size() == 5));

  struct WindowCase {
    const char* filter;
    size_t first_wide;
    size_t first_capped;
  };
  const std::array<WindowCase, 3> windows = {{
      {" WHERE gop_start_time_ns >= 1000000001", 1, 1},
      {" WHERE gop_start_time_ns >= 1000000002", 1, 1},
      {" WHERE gop_start_time_ns >= 1000000003", 1, 2},
  }};
  for (const auto& window : windows) {
    INFO("filter " << window.filter);
    std::string wide_query = select;
    wide_query += "20)";
    wide_query += window.filter;
    wide_query += order;
    const auto wide = Rows(*session.Query(wide_query));
    REQUIRE((wide == std::vector<std::vector<std::string>>(
                         all_wide.begin() + static_cast<std::ptrdiff_t>(window.first_wide),
                         all_wide.end())));
    std::string capped_query = select;
    capped_query += "2)";
    capped_query += window.filter;
    capped_query += order;
    const auto capped = Rows(*session.Query(capped_query));
    REQUIRE((capped == std::vector<std::vector<std::string>>(
                           all_capped.begin() + static_cast<std::ptrdiff_t>(window.first_capped),
                           all_capped.end())));
  }

  const auto wide_end =
      Rows(*session.Query(select + "20) WHERE gop_start_time_ns <= 1000000003" + order));
  REQUIRE((wide_end == std::vector<std::vector<std::string>>{all_wide[0], all_wide[1]}));
}

TEST_CASE("a pushed time window keeps every video topic's gop ordinals", "[mcap_functions]") {
  const ScratchPath path("/tmp/hyleon_mcap_functions_windowed_gop_ordinals_topics.mcap");
  WriteInterleavedChunkedVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();
  const std::string select =
      "SELECT source_topic, gop_index, first_frame_index, frame_count, gop_start_time_ns "
      "FROM mcap_video_gops('" +
      path + "', 20)";
  const std::string order = " ORDER BY source_topic, gop_start_time_ns";
  const auto all = Rows(*session.Query(select + order));
  REQUIRE((all.size() == 5));

  const auto windowed =
      Rows(*session.Query(select + " WHERE gop_start_time_ns >= 1000000003" + order));
  std::vector<std::vector<std::string>> expected;
  for (const auto& row : all) {
    if (std::stoll(row[4]) >= 1000000003) {
      expected.push_back(row);
    }
  }
  REQUIRE((windowed == expected));
}
