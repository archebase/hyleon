#include "catch.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/sql/functions/mcap_row_writer.hpp"
#include "hyleon/sql/functions/mcap_writer.hpp"

#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"

using namespace hyleon::sql;
using namespace ::hyleon::testing;

namespace {

using hyleon::sql::McapMessage;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ImageMessage;
using ::hyleon::testing::Rows;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WriteMcapFile;

const char* MessageColumns() {
  return "SELECT channel_id, topic, sequence, log_time_ns, publish_time_ns, data, byte_offset, "
         "chunk_offset FROM mcap_messages('";
}

std::vector<int64_t> LogTimes() {
  return {1000000000LL, 1000000001LL, 1000000002LL, 1000000003LL};
}

void WriteImageEpisode(const std::string& path, const std::vector<int64_t>& log_times) {
  std::vector<McapMessage> messages;
  messages.reserve(log_times.size());
  for (const auto log_time : log_times) {
    ::hyleon::testing::ImageMessageFields fields;
    fields.log_time_ns = log_time;
    fields.data = "pixels";
    messages.push_back(ImageMessage(fields));
  }
  WriteMcapFile(path, messages);
}

std::vector<std::vector<std::string>> MessageRows(duckdb::Connection& session,
                                                  const std::string& path,
                                                  const std::string& tail = "") {
  return Rows(*session.Query(MessageColumns() + path + "')" + tail));
}

}

TEST_CASE("mcap row writer preserves empty and embedded-NUL strings", "[mcap_records_emit]") {
  duckdb::DataChunk output;
  duckdb::vector<duckdb::LogicalType> types;
  for (int column = 0; column < 4; column++) {
    types.push_back(duckdb::LogicalType::VARCHAR);
  }
  output.Initialize(duckdb::Allocator::DefaultAllocator(), types);
  output.SetChildCardinality(1);
  McapRowWriter writer(output);
  writer.SetRow(0);
  const std::string embedded("a\0b", 3);
  writer.Append(std::string_view());
  writer.Append(embedded);
  writer.Append("literal");
  writer.Append(std::string("owned"));
  REQUIRE((output.data[0].GetValue(0).GetValue<std::string>().empty()));
  const auto middle = output.data[1].GetValue(0).GetValue<std::string>();
  REQUIRE((middle.size() == 3));
  REQUIRE((middle == embedded));
  REQUIRE((output.data[2].GetValue(0).GetValue<std::string>() == "literal"));
  REQUIRE((output.data[3].GetValue(0).GetValue<std::string>() == "owned"));
}

TEST_CASE("mcap_messages writes a full row across every column", "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_full.mcap");
  const auto log_times = LogTimes();
  WriteImageEpisode(path, log_times);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = MessageRows(session, path, " ORDER BY log_time_ns");
  REQUIRE((rows.size() == log_times.size()));
  for (size_t index = 0; index < rows.size(); index++) {
    REQUIRE((rows[index][1] == "/cam_0/image_raw"));
    REQUIRE((rows[index][3] == std::to_string(log_times[index])));
    REQUIRE((rows[index][5] == "pixels"));
  }
  REQUIRE((MessageRows(session, path, " WHERE chunk_offset IS NULL").size() == log_times.size()));
}

TEST_CASE("mcap_messages fills a column the select list never names", "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_unnamed.mcap");
  const auto log_times = LogTimes();
  WriteImageEpisode(path, log_times);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = Rows(*session.Query(MessageColumns() + path + "') ORDER BY log_time_ns"));
  REQUIRE((rows.size() == log_times.size()));
  for (size_t index = 0; index < rows.size(); index++) {
    REQUIRE((rows[index][3] == std::to_string(log_times[index])));
    REQUIRE((rows[index][5] == "pixels"));
  }
}

TEST_CASE("mcap_messages writes rows a chunk at a time", "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_saturated.mcap");
  std::vector<int64_t> log_times;
  for (int64_t index = 0; index < static_cast<int64_t>(STANDARD_VECTOR_SIZE) + 7; index++) {
    log_times.push_back(1000000000LL + index);
  }
  WriteImageEpisode(path, log_times);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto ordered = MessageRows(session, path, " ORDER BY log_time_ns");
  REQUIRE((ordered.size() == log_times.size()));
  REQUIRE((ordered.size() > static_cast<size_t>(STANDARD_VECTOR_SIZE)));
  for (size_t index = 0; index < ordered.size(); index++) {
    REQUIRE((ordered[index][3] == std::to_string(log_times[index])));
    REQUIRE((ordered[index][5] == "pixels"));
  }

  const auto counted = Rows(*session.Query(
      "SELECT count(*), count(DISTINCT log_time_ns) FROM mcap_messages('" + path + "')"));
  REQUIRE((counted.size() == 1));
  REQUIRE((counted[0][0] == std::to_string(log_times.size())));
  REQUIRE((counted[0][1] == std::to_string(log_times.size())));
}

std::string MessageContainerWithTimes(uint64_t log_time_ns, uint64_t publish_time_ns) {
  auto out = ::hyleon::testing::ContainerStart("ros2", "hand-crafted");
  std::string schema;
  ::hyleon::testing::PutU16(schema, 1);
  ::hyleon::testing::PutString(schema, "sensor_msgs/msg/Image");
  ::hyleon::testing::PutString(schema, "ros2msg");
  ::hyleon::testing::PutU32(schema, 0);
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  std::string channel;
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/image_raw");
  ::hyleon::testing::PutString(channel, "json");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  std::string message;
  ::hyleon::testing::PutU16(message, 1);
  ::hyleon::testing::PutU32(message, 0);
  ::hyleon::testing::PutU64(message, log_time_ns);
  ::hyleon::testing::PutU64(message, publish_time_ns);
  message.append("pixels");
  ::hyleon::testing::PutRecord(out, 0x05, message);
  ::hyleon::testing::PutRecord(out, 0x0F, "");
  return ::hyleon::testing::SummaryOf(out, {{0x03, schema}, {0x04, channel}});
}

TEST_CASE("mcap_messages refuses a message timestamp past a BIGINT", "[mcap_records_emit]") {
  const uint64_t valid = 1000000000ULL;
  const uint64_t beyond = 0xFFFFFFFFFFFFFFFFULL;
  EngineFixture fixture;
  auto& session = fixture.Session();

  SECTION("a log time past INT64_MAX is refused instead of wrapping negative") {
    const ScratchPath path("/tmp/hyleon_mcap_records_emit_beyond_log_time.mcap");
    ::hyleon::testing::WriteBytes(path, MessageContainerWithTimes(beyond, valid));
    auto result =
        session.Query("SELECT log_time_ns, publish_time_ns FROM mcap_messages('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("9223372036854775807") != std::string::npos));
  }

  SECTION("a publish time past INT64_MAX is refused instead of wrapping negative") {
    const ScratchPath path("/tmp/hyleon_mcap_records_emit_beyond_publish_time.mcap");
    ::hyleon::testing::WriteBytes(path, MessageContainerWithTimes(valid, beyond));
    auto result =
        session.Query("SELECT log_time_ns, publish_time_ns FROM mcap_messages('" + path + "')");
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("9223372036854775807") != std::string::npos));
  }

  SECTION("both timestamps at INT64_MAX stay readable") {
    const int64_t limit = std::numeric_limits<int64_t>::max();
    const ScratchPath path("/tmp/hyleon_mcap_records_emit_int64_limit.mcap");
    ::hyleon::testing::WriteBytes(path, MessageContainerWithTimes(static_cast<uint64_t>(limit),
                                                                  static_cast<uint64_t>(limit)));
    const auto rows = Rows(
        *session.Query("SELECT log_time_ns, publish_time_ns FROM mcap_messages('" + path + "')"));
    REQUIRE((rows.size() == 1));
    REQUIRE((rows[0][0] == std::to_string(limit)));
    REQUIRE((rows[0][1] == std::to_string(limit)));
  }
}

TEST_CASE("mcap_rows keep whole rows under a projection and a filter", "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_projection.mcap");
  const auto log_times = LogTimes();
  WriteImageEpisode(path, log_times);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = Rows(*session.Query("SELECT topic, log_time_ns FROM mcap_messages('" + path +
                                        "') WHERE log_time_ns >= " + std::to_string(log_times[2]) +
                                        " ORDER BY log_time_ns"));
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0][1] == std::to_string(log_times[2])));
  REQUIRE((rows[1][1] == std::to_string(log_times[3])));
}

TEST_CASE("mcap_messages keeps every message of a chunk larger than one output batch",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_bigchunk.mcap");
  const size_t total = static_cast<size_t>(STANDARD_VECTOR_SIZE) + 7;
  {
    auto fs = duckdb::FileSystem::CreateLocal();
    hyleon::sql::McapStreamWriter writer;
    writer.Open(*fs, path, {.profile = "ros2", .library = "hyleon"}, false);
    for (size_t index = 0; index < total; index++) {
      ::hyleon::testing::ImageMessageFields fields;
      fields.log_time_ns = 1000000000LL + static_cast<int64_t>(index);
      fields.data = "px";
      writer.Write(ImageMessage(fields));
    }
    writer.Finish();
  }

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto counted = Rows(*session.Query(
      "SELECT count(*), count(DISTINCT log_time_ns) FROM mcap_messages('" + path + "')"));
  REQUIRE((counted[0][0] == std::to_string(total)));
  REQUIRE((counted[0][1] == std::to_string(total)));

  const auto ordered = MessageRows(session, path, " ORDER BY log_time_ns");
  REQUIRE((ordered.size() == total));
  for (size_t index = 0; index < ordered.size(); index++) {
    REQUIRE((ordered[index][3] == std::to_string(1000000000LL + static_cast<int64_t>(index))));
    REQUIRE((ordered[index][5] == "px"));
  }
}

TEST_CASE("mcap_messages keeps every message of a summaryless chunk larger than one output batch",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_summaryless_bigchunk.mcap");
  const size_t total = static_cast<size_t>(STANDARD_VECTOR_SIZE) + 7;
  {
    auto fs = duckdb::FileSystem::CreateLocal();
    hyleon::sql::McapStreamWriter writer;
    writer.Open(*fs, path, {.profile = "ros2", .library = "hyleon"}, false);
    for (size_t index = 0; index < total; index++) {
      ::hyleon::testing::ImageMessageFields fields;
      fields.log_time_ns = 1000000000LL + static_cast<int64_t>(index);
      fields.data = "px";
      writer.Write(ImageMessage(fields));
    }
    writer.Finish();
  }
  ::hyleon::testing::WriteBytes(path, ::hyleon::testing::WithoutSummaryPointer(
                                          ::hyleon::testing::ReadFile(std::string(path))));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto counted = Rows(*session.Query(
      "SELECT count(*), count(DISTINCT log_time_ns) FROM mcap_messages('" + path + "')"));
  REQUIRE((counted[0][0] == std::to_string(total)));
  REQUIRE((counted[0][1] == std::to_string(total)));
}

TEST_CASE("mcap_schemas reads every schema when the summary omits schema records",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_summary_omits_schemas.mcap");
  auto out = ::hyleon::testing::ContainerStart("ros2", "hand-crafted");
  constexpr uint16_t kSchemaCount = 2200;
  for (uint16_t id = 1; id <= kSchemaCount; id++) {
    std::string schema;
    ::hyleon::testing::PutU16(schema, id);
    ::hyleon::testing::PutString(schema, "schema_" + std::to_string(id));
    ::hyleon::testing::PutString(schema, "ros2msg");
    ::hyleon::testing::PutU32(schema, 0);
    ::hyleon::testing::PutRecord(out, 0x03, schema);
  }
  std::string channel;
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/image_raw");
  ::hyleon::testing::PutString(channel, "json");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  ::hyleon::testing::WriteBytes(path, ::hyleon::testing::SummaryOf(out, {{0x04, channel}}));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto schemas = Rows(
      *session.Query("SELECT count(*), min(schema_id), max(schema_id), count(DISTINCT schema_id) "
                     "FROM mcap_schemas('" +
                     path + "')"));
  REQUIRE((schemas[0][0] == std::to_string(kSchemaCount)));
  REQUIRE((schemas[0][1] == "1"));
  REQUIRE((schemas[0][2] == std::to_string(kSchemaCount)));
  REQUIRE((schemas[0][3] == std::to_string(kSchemaCount)));
}

TEST_CASE("mcap_schemas does not duplicate summary schemas when channels are indexed",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_summary_only_schemas.mcap");
  auto out = ::hyleon::testing::ContainerStart("ros2", "hand-crafted");
  auto schema_payload = [](uint16_t id) {
    std::string schema;
    ::hyleon::testing::PutU16(schema, id);
    ::hyleon::testing::PutString(schema, "schema_" + std::to_string(id));
    ::hyleon::testing::PutString(schema, "ros2msg");
    ::hyleon::testing::PutU32(schema, 0);
    return schema;
  };
  const auto first_schema = schema_payload(1);
  const auto second_schema = schema_payload(2);
  ::hyleon::testing::PutRecord(out, 0x03, first_schema);
  ::hyleon::testing::PutRecord(out, 0x03, second_schema);
  std::string channel;
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutU16(channel, 1);
  ::hyleon::testing::PutString(channel, "/cam_0/image_raw");
  ::hyleon::testing::PutString(channel, "json");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  ::hyleon::testing::WriteBytes(path, ::hyleon::testing::SummaryOf(out, {{0x03, first_schema}}));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto schemas = Rows(*session.Query(
      "SELECT count(*), count(DISTINCT schema_id) FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas[0][0] == "2"));
  REQUIRE((schemas[0][1] == "2"));
  const auto channels = Rows(*session.Query(
      "SELECT count(*), count(DISTINCT channel_id) FROM mcap_channels('" + path + "')"));
  REQUIRE((channels[0][0] == "1"));
  REQUIRE((channels[0][1] == "1"));
}

TEST_CASE("mcap_schemas reads every schema when a chunked summary omits schema records",
          "[mcap_records_emit]") {
  const ScratchPath source("/tmp/hyleon_mcap_records_emit_chunked_summary_source.mcap");
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_chunked_summary_omits_schemas.mcap");
  {
    auto fs = duckdb::FileSystem::CreateLocal();
    hyleon::sql::McapStreamWriter writer;
    writer.Open(*fs, source, {.profile = "ros2", .library = "hyleon"}, false);
    ::hyleon::testing::ImageMessageFields fields;
    fields.log_time_ns = 1000000000LL;
    fields.data = "px";
    writer.Write(ImageMessage(fields));
    writer.Finish();
  }
  const auto original = ::hyleon::testing::ReadFile(std::string(source));
  const auto records = ::hyleon::testing::ContainerRecords(original);
  uint64_t summary_start = 0;
  for (const auto& record : records) {
    if (record.opcode == 0x0F) {
      summary_start = record.offset + hyleon::sql::kMcapRecordPrefixBytes + record.payload.size();
      break;
    }
  }
  REQUIRE((summary_start != 0));
  std::string rebuilt = original.substr(0, static_cast<size_t>(summary_start));
  for (const auto& record : records) {
    if (record.offset < summary_start || record.opcode == 0x03 || record.opcode == 0x02) {
      continue;
    }
    ::hyleon::testing::PutRecord(rebuilt, record.opcode, record.payload);
  }
  ::hyleon::testing::ContainerEnd(rebuilt, summary_start);
  ::hyleon::testing::WriteBytes(path, rebuilt);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto schemas = Rows(*session.Query(
      "SELECT count(*), min(schema_id), max(schema_id) FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas[0][0] == "1"));
  REQUIRE((schemas[0][1] == "1"));
  REQUIRE((schemas[0][2] == "1"));
  const auto messages = Rows(*session.Query(
      "SELECT count(*), min(chunk_offset), max(chunk_offset) FROM mcap_messages('" + path + "')"));
  REQUIRE((messages[0][0] == "1"));
  REQUIRE((messages[0][1] != "NULL"));
}

namespace {

std::string ChunkedImageContainer(bool summarise_channel) {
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
  ::hyleon::testing::PutString(channel, "json");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(out, 0x04, channel);
  std::string records;
  std::string message;
  ::hyleon::testing::PutU16(message, ChannelId);
  ::hyleon::testing::PutU32(message, 0);
  ::hyleon::testing::PutU64(message, 1000000000ULL);
  ::hyleon::testing::PutU64(message, 1000000000ULL);
  message.append("pixels");
  ::hyleon::testing::PutRecord(records, 0x05, message);
  const auto chunk_start = static_cast<uint64_t>(out.size());
  std::string chunk_payload;
  ::hyleon::testing::PutU64(chunk_payload, 1000000000ULL);
  ::hyleon::testing::PutU64(chunk_payload, 1000000000ULL);
  ::hyleon::testing::PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
  ::hyleon::testing::PutU32(chunk_payload, 0);
  ::hyleon::testing::PutString(chunk_payload, "");
  ::hyleon::testing::PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
  chunk_payload.append(records);
  ::hyleon::testing::PutRecord(out, 0x06, chunk_payload);
  const auto chunk_length = static_cast<uint64_t>(out.size()) - chunk_start;
  ::hyleon::testing::PutRecord(out, 0x0F, "");
  const auto summary_start = static_cast<uint64_t>(out.size());
  ::hyleon::testing::PutRecord(out, 0x03, schema);
  if (summarise_channel) {
    ::hyleon::testing::PutRecord(out, 0x04, channel);
  }
  std::string chunk_index;
  ::hyleon::testing::PutU64(chunk_index, 1000000000ULL);
  ::hyleon::testing::PutU64(chunk_index, 1000000000ULL);
  ::hyleon::testing::PutU64(chunk_index, chunk_start);
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  std::string channel_offsets;
  ::hyleon::testing::PutU16(channel_offsets, ChannelId);
  ::hyleon::testing::PutU64(channel_offsets, 0);
  ::hyleon::testing::PutU32(chunk_index, static_cast<uint32_t>(channel_offsets.size()));
  chunk_index.append(channel_offsets);
  ::hyleon::testing::PutU64(chunk_index, 0);
  ::hyleon::testing::PutString(chunk_index, "");
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  ::hyleon::testing::PutU64(chunk_index, chunk_length);
  ::hyleon::testing::PutRecord(out, 0x08, chunk_index);
  ::hyleon::testing::ContainerEnd(out, summary_start);
  return out;
}

}

TEST_CASE("mcap_messages names the topic of a channel the summary never lists",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_unlisted_channel.mcap");
  ::hyleon::testing::WriteBytes(path, ChunkedImageContainer(false));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = MessageRows(session, path);
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][1] == "/cam_0/image_raw"));
  REQUIRE((rows[0][3] == std::to_string(1000000000LL)));
  REQUIRE((rows[0][5] == "pixels"));

  const auto channels = Rows(*session.Query("SELECT topic FROM mcap_channels('" + path + "')"));
  REQUIRE((channels.size() == 1));
  REQUIRE((channels[0][0] == rows[0][1]));
}

TEST_CASE("mcap_messages keeps the topic when the summary does list the channel",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_listed_channel.mcap");
  ::hyleon::testing::WriteBytes(path, ChunkedImageContainer(true));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = MessageRows(session, path);
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][1] == "/cam_0/image_raw"));
}

TEST_CASE("mcap_channels lists each channel once when the footer drops the summary pointer",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_summaryless_channels.mcap");
  std::vector<McapMessage> messages;
  for (const char* const topic : {"/cam_0/image_raw", "/cam_1/image_raw"}) {
    ::hyleon::testing::ImageMessageFields fields;
    fields.topic = topic;
    fields.log_time_ns = 1000000000LL;
    fields.data = "pixels";
    messages.push_back(ImageMessage(fields));
  }
  WriteMcapFile(path, messages);
  ::hyleon::testing::WriteBytes(path, ::hyleon::testing::WithoutSummaryPointer(
                                          ::hyleon::testing::ReadFile(std::string(path))));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto channels =
      Rows(*session.Query("SELECT channel_id, topic, message_encoding FROM mcap_channels('" + path +
                          "') ORDER BY channel_id"));
  REQUIRE((channels.size() == 2));
  REQUIRE((channels[0][0] == "1"));
  REQUIRE((channels[0][1] == "/cam_0/image_raw"));
  REQUIRE((channels[0][2] == "cdr"));
  REQUIRE((channels[1][0] == "2"));
  REQUIRE((channels[1][1] == "/cam_1/image_raw"));
  REQUIRE((channels[1][2] == "cdr"));

  const auto schemas =
      Rows(*session.Query("SELECT schema_id, name FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas.size() == 1));
  REQUIRE((schemas[0][1] == "sensor_msgs/msg/Image"));
}

TEST_CASE("mcap_channels lists each chunked channel once when the footer drops the summary pointer",
          "[mcap_records_emit]") {
  const ScratchPath path("/tmp/hyleon_mcap_records_emit_summaryless_chunked_channels.mcap");
  {
    auto fs = duckdb::FileSystem::CreateLocal();
    hyleon::sql::McapStreamWriter writer;
    writer.Open(*fs, path, {.profile = "ros2", .library = "hyleon"}, false);
    ::hyleon::testing::ImageMessageFields fields;
    fields.log_time_ns = 1000000000LL;
    fields.data = "pixels";
    writer.Write(ImageMessage(fields));
    writer.Write(ImageMessage(fields));
    writer.Finish();
  }
  ::hyleon::testing::WriteBytes(path, ::hyleon::testing::WithoutSummaryPointer(
                                          ::hyleon::testing::ReadFile(std::string(path))));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto channels = Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels('" + path +
                                            "') ORDER BY channel_id"));
  REQUIRE((channels.size() == 1));
  REQUIRE((channels[0][0] == "1"));
  REQUIRE((channels[0][1] == "/cam_0/image_raw"));

  const auto schemas = Rows(*session.Query("SELECT count(*) FROM mcap_schemas('" + path + "')"));
  REQUIRE((schemas[0][0] == "1"));
}
