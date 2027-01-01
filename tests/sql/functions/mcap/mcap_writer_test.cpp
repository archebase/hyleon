#include "hyleon/sql/functions/mcap_writer.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"
#include "hyleon/sql/functions/mcap_format.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
#include "mcap_writer_test_support.hpp"

using namespace ::hyleon::common;
using namespace ::hyleon::testing;

namespace hyleon::sql {

using duckdb::FileOpener;
using duckdb::FileOpenFlags;
using duckdb::optional_ptr;
using duckdb::StringUtil;

namespace {

using ::hyleon::testing::ContainerRecord;
using ::hyleon::testing::ContainerRecords;
using ::hyleon::testing::ContainerStart;
using ::hyleon::testing::CountOpcodes;
using ::hyleon::testing::DataSectionOffset;
using ::hyleon::testing::EngineFileSystemFixture;
using ::hyleon::testing::ReadU32;
using ::hyleon::testing::ReadU64;
using ::hyleon::testing::RequireAppendOutcome;
using ::hyleon::testing::SchemaMessage;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WriteMcapFile;

constexpr ::hyleon::testing::MessageSchema kVideoSchema{"foxglove.CompressedVideo", "\x08\x01",
                                                        "protobuf", "protobuf"};

struct StatisticsFields {
  uint64_t message_count = 0;
  uint16_t schema_count = 0;
  uint32_t channel_count = 0;
  uint32_t attachment_count = 0;
  uint32_t metadata_count = 0;
  uint32_t chunk_count = 0;
};

StatisticsFields ReadStatistics(const std::string& payload) {
  StatisticsFields fields;
  fields.message_count = ReadU64(payload, 0);
  fields.schema_count = static_cast<uint16_t>(ReadU32(payload, 8) & 0xFFFFU);
  fields.channel_count = ReadU32(payload, 10);
  fields.attachment_count = ReadU32(payload, 14);
  fields.metadata_count = ReadU32(payload, 18);
  fields.chunk_count = ReadU32(payload, 22);
  return fields;
}

struct ChunkIndexFields {
  uint64_t chunk_start_offset = 0;
  uint64_t compressed_size = 0;
  uint64_t uncompressed_size = 0;
};

ChunkIndexFields ReadChunkIndex(const std::string& payload) {
  ChunkIndexFields fields;
  fields.chunk_start_offset = ReadU64(payload, 16);
  const auto offset_bytes = ReadU32(payload, 32);
  std::size_t cursor = std::size_t{36} + offset_bytes + 8;
  const auto compression_bytes = ReadU32(payload, cursor);
  cursor += 4 + compression_bytes;
  fields.compressed_size = ReadU64(payload, cursor);
  fields.uncompressed_size = ReadU64(payload, cursor + 8);
  return fields;
}

uint64_t ChunkRecordsSize(const std::string& payload) {
  const auto compression_bytes = ReadU32(payload, 28);
  return ReadU64(payload, 32 + compression_bytes);
}

std::string ChunkRecords(const std::string& payload) {
  const auto compression_bytes = ReadU32(payload, 28);
  const auto records_bytes = ReadU64(payload, 32 + compression_bytes);
  return payload.substr(40 + compression_bytes, static_cast<std::size_t>(records_bytes));
}

std::vector<McapMessage> MessagesWithFreshIds(size_t count, bool by_schema) {
  std::vector<McapMessage> messages;
  messages.reserve(count);
  for (size_t index = 0; index < count; index++) {
    auto message = SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"});
    if (by_schema) {
      message.schema_name = "schema_" + std::to_string(index);
    } else {
      message.topic = "/cam_" + std::to_string(index);
    }
    messages.push_back(std::move(message));
  }
  return messages;
}

void WriteOneMessage(duckdb::FileSystem& fs, const ScratchPath& path, const std::string& topic,
                     int64_t log_time, const std::string& payload, bool append) {
  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, append);
  writer.Write(SchemaMessage(kVideoSchema, {topic, log_time, payload}));
  writer.Finish();
}

void WriteChunkedMessages(const ScratchPath& path, duckdb::FileSystem& fs,
                          const std::string& payload) {
  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
  for (int64_t index = 0; index < 3; index++) {
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", 100 + index, payload}));
  }
  writer.Finish();
}

void RequireStatisticsRecordMessageCount(const std::string& file) {
  const auto records = ContainerRecords(file);
  bool statistics_seen = false;
  for (const auto& record : records) {
    if (record.opcode == 0x0B) {
      REQUIRE((ReadU64(record.payload, 0) == 4));
      statistics_seen = true;
    }
  }
  REQUIRE(statistics_seen);
}

}

TEST_CASE("an MCAP file starts and ends with the magic", "[mcap_writer]") {
  const auto file = WriteMcap({}, "", "hyleon");
  REQUIRE((file.size() > 16));
  REQUIRE((file.compare(0, kMcapMagic.size(), kMcapMagic.data(), kMcapMagic.size()) == 0));
  REQUIRE((file.compare(file.size() - kMcapMagic.size(), kMcapMagic.size(), kMcapMagic.data(),
                        kMcapMagic.size()) == 0));
}

TEST_CASE("two topics become two channels over one schema", "[mcap_writer]") {
  const std::vector<McapMessage> messages = {
      SchemaMessage(kVideoSchema, {"/cam_0", 100, "first"}),
      SchemaMessage(kVideoSchema, {"/cam_1", 200, "second"}),
      SchemaMessage(kVideoSchema, {"/cam_0", 300, "third"}),
  };
  const auto records = ContainerRecords(WriteMcap(messages, "ros1", "hyleon"));

  size_t headers = 0;
  size_t schemas = 0;
  size_t channels = 0;
  size_t message_records = 0;
  size_t data_ends = 0;
  size_t footers = 0;
  for (const auto& record : records) {
    if (record.opcode == 0x01) {
      headers++;
    } else if (record.opcode == 0x03) {
      schemas++;
    } else if (record.opcode == 0x04) {
      channels++;
    } else if (record.opcode == 0x05) {
      message_records++;
    } else if (record.opcode == 0x0F) {
      data_ends++;
    } else if (record.opcode == 0x02) {
      footers++;
    }
  }
  REQUIRE((headers == 1));
  REQUIRE((schemas == 2));
  REQUIRE((channels == 4));
  REQUIRE((message_records == 3));
  REQUIRE((data_ends == 1));
  REQUIRE((footers == 1));
}

TEST_CASE("a message keeps its topic, its timestamp and its bytes", "[mcap_writer]") {
  const std::vector<McapMessage> messages = {
      SchemaMessage(kVideoSchema, {"/cam_0", 123456789, "payload"})};
  const auto records = ContainerRecords(WriteMcap(messages, "", "hyleon"));
  bool seen = false;
  for (const auto& record : records) {
    if (record.opcode != 0x05) {
      continue;
    }
    REQUIRE((record.payload.size() == 2 + 4 + 8 + 8 + 7));
    const auto log_time = ReadU64(record.payload, 6);
    REQUIRE((log_time == 123456789));
    REQUIRE((record.payload.compare(record.payload.size() - 7, 7, "payload") == 0));
    seen = true;
  }
  REQUIRE(seen);
}

TEST_CASE("an append rewrites a container whose summary covers both runs", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_append_summary.mcap");

  WriteMcapFile(path, {SchemaMessage(kVideoSchema, {"/cam_0", 100, "first"})}, "");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, true);
  writer.Write(SchemaMessage(kVideoSchema, {"/cam_1", 200, "second"}));
  writer.Finish();

  hyleon::storage::LanceObjectLocation location;
  location.uri = path;
  const auto summary = ReadEpisodeSummary(location);
  REQUIRE((summary.message_count == 2));
  REQUIRE((summary.channels.size() == 2));
  REQUIRE((summary.channels[0].topic == "/cam_0"));
  REQUIRE((summary.channels[1].topic == "/cam_1"));
}

TEST_CASE("an append keeps the data section of a container that holds chunks", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_append_chunks.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  const std::string payload(2ULL * 1024ULL * 1024ULL, 'x');
  WriteChunkedMessages(path, fs, payload);

  const auto before = ::hyleon::testing::ReadFile(path.c_str());
  REQUIRE((CountOpcodes(before, 0x06) == 2));
  const auto data_section = DataSectionOffset(before);
  REQUIRE((data_section > 0));
  const auto prefix = before.substr(0, data_section);

  WriteOneMessage(fs, path, "/cam_1", 200, "appended", true);

  const auto after = ::hyleon::testing::ReadFile(path.c_str());
  REQUIRE((after.compare(0, prefix.size(), prefix) == 0));
  REQUIRE((CountOpcodes(after, 0x06) == 3));
  REQUIRE((CountOpcodes(after, 0x08) == 3));
  REQUIRE((CountOpcodes(after, 0x0F) == 1));
  REQUIRE((CountOpcodes(after, 0x02) == 1));
  RequireStatisticsRecordMessageCount(after);
  REQUIRE(!std::ifstream(path + ".tmp").good());
}

TEST_CASE("an append stops at a chunk record whose length outruns the file", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_append_short_chunk.mcap");

  auto container = ContainerStart("", "hyleon");
  const auto prefix = container;
  container.push_back(static_cast<char>(0x06));
  ::hyleon::testing::PutU64(container, std::numeric_limits<uint64_t>::max());
  ::hyleon::testing::WriteFile(path, container);

  EngineFileSystemFixture fixture;
  RequireAppendOutcome(fixture.FileSystem(), path, false, prefix);
}

const ::hyleon::testing::ContainerRecord& RecordWithOpcode(
    const std::vector<::hyleon::testing::ContainerRecord>& records, uint8_t opcode) {
  const auto record = std::find_if(records.begin(), records.end(), [&](const auto& candidate) {
    return candidate.opcode == opcode;
  });
  REQUIRE((record != records.end()));
  return *record;
}

const ::hyleon::testing::ContainerRecord& RecordAtOffset(
    const std::vector<::hyleon::testing::ContainerRecord>& records, uint64_t offset) {
  const auto record = std::find_if(records.begin(), records.end(), [&](const auto& candidate) {
    return candidate.offset == offset;
  });
  REQUIRE((record != records.end()));
  return *record;
}

void RequireDataEndCrc(const std::string& file, const ::hyleon::testing::ContainerRecord& record) {
  REQUIRE((record.payload.size() == 4));
  REQUIRE((ReadU32(record.payload, 0) == Crc32(file.substr(0, record.offset))));
}

void RequireStatistics(const std::string& payload, const StatisticsFields& expected) {
  const auto fields = ReadStatistics(payload);
  REQUIRE((fields.message_count == expected.message_count));
  REQUIRE((fields.schema_count == expected.schema_count));
  REQUIRE((fields.channel_count == expected.channel_count));
  REQUIRE((fields.attachment_count == expected.attachment_count));
  REQUIRE((fields.metadata_count == expected.metadata_count));
  REQUIRE((fields.chunk_count == expected.chunk_count));
}

TEST_CASE("a built container ends its data section with the crc of the bytes before it",
          "[mcap_writer]") {
  const auto file =
      WriteMcap({SchemaMessage(kVideoSchema, {"/cam_0", 100, "first"})}, "ros1", "hyleon");
  const auto records = ContainerRecords(file);
  RequireDataEndCrc(file, RecordWithOpcode(records, 0x0F));
  StatisticsFields expected;
  expected.message_count = 1;
  expected.schema_count = 1;
  expected.channel_count = 1;
  RequireStatistics(RecordWithOpcode(records, 0x0B).payload, expected);
}

TEST_CASE("a streamed container writes conforming statistics and chunk indexes", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_summary_counts.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  {
    McapStreamWriter writer;
    writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
    writer.DeclareSchema(7, "test.Schema", "raw", "");
    writer.DeclareChannel(3, "/declared", 7, "raw", {{"origin", "declared"}});
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", 100, "first"}));
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", 200, "second"}));
    writer.Finish();
  }

  const auto file = ::hyleon::testing::ReadFile(path.c_str());
  const auto records = ContainerRecords(file);
  RequireDataEndCrc(file, RecordWithOpcode(records, 0x0F));
  StatisticsFields expected;
  expected.message_count = 2;
  expected.schema_count = 2;
  expected.channel_count = 2;
  expected.chunk_count = 1;
  RequireStatistics(RecordWithOpcode(records, 0x0B).payload, expected);
  const auto& chunk = RecordWithOpcode(records, 0x06);
  const auto chunk_index = ReadChunkIndex(RecordWithOpcode(records, 0x08).payload);
  REQUIRE((chunk_index.chunk_start_offset == chunk.offset));
  REQUIRE((chunk_index.compressed_size == chunk_index.uncompressed_size));
  REQUIRE((chunk_index.uncompressed_size == ChunkRecordsSize(chunk.payload)));
}

TEST_CASE("a streamed container indexes messages at their record start", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_message_index_offsets.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  {
    McapStreamWriter writer;
    writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", 100, "first"}));
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", 200, "second"}));
    writer.Finish();
  }

  const auto file = ::hyleon::testing::ReadFile(path.c_str());
  const auto records = ContainerRecords(file);
  const auto chunk_records = ChunkRecords(RecordWithOpcode(records, 0x06).payload);
  std::vector<uint64_t> message_offsets;
  for (std::size_t cursor = 0; cursor < chunk_records.size();) {
    const auto opcode = static_cast<uint8_t>(chunk_records[cursor]);
    const auto length = ReadU64(chunk_records, cursor + 1);
    if (opcode == 0x05) {
      message_offsets.push_back(cursor);
    }
    cursor += kMcapRecordPrefixBytes + static_cast<std::size_t>(length);
  }
  REQUIRE((message_offsets.size() == 2));

  const auto& index = RecordWithOpcode(records, 0x07).payload;
  REQUIRE((::hyleon::testing::ReadU16(index, 0) == 1));
  REQUIRE((ReadU32(index, 2) == 32));
  const std::array<uint64_t, 2> expected_times = {100, 200};
  for (std::size_t entry = 0; entry < expected_times.size(); entry++) {
    const auto base = 6 + entry * 16;
    REQUIRE((ReadU64(index, base) == expected_times[entry]));
    REQUIRE((ReadU64(index, base + 8) == message_offsets[entry]));
    REQUIRE((static_cast<uint8_t>(chunk_records[message_offsets[entry]]) == 0x05));
  }
}

TEST_CASE("an append keeps its attachments and metadata records indexed", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_append_attachment.mcap");

  auto container = ContainerStart("", "hyleon");
  std::string schema;
  ::hyleon::testing::PutU16(schema, 5);
  ::hyleon::testing::PutString(schema, "test.Schema");
  ::hyleon::testing::PutString(schema, "raw");
  ::hyleon::testing::PutU32(schema, 0);
  ::hyleon::testing::PutRecord(container, 0x03, schema);
  std::string channel;
  ::hyleon::testing::PutU16(channel, 2);
  ::hyleon::testing::PutU16(channel, 5);
  ::hyleon::testing::PutString(channel, "/kept");
  ::hyleon::testing::PutString(channel, "raw");
  ::hyleon::testing::PutU32(channel, 0);
  ::hyleon::testing::PutRecord(container, 0x04, channel);

  std::string attachment;
  ::hyleon::testing::PutU64(attachment, 111);
  ::hyleon::testing::PutU64(attachment, 222);
  ::hyleon::testing::PutString(attachment, "blob.bin");
  ::hyleon::testing::PutString(attachment, "application/octet-stream");
  ::hyleon::testing::PutU64(attachment, 3);
  attachment.append("abc");
  ::hyleon::testing::PutU32(attachment, 0);
  ::hyleon::testing::PutRecord(container, 0x09, attachment);

  std::string metadata;
  ::hyleon::testing::PutString(metadata, "session");
  std::string entries;
  ::hyleon::testing::PutString(entries, "operator");
  ::hyleon::testing::PutString(entries, "eric");
  ::hyleon::testing::PutU32(metadata, static_cast<uint32_t>(entries.size()));
  metadata.append(entries);
  ::hyleon::testing::PutRecord(container, 0x0C, metadata);

  ::hyleon::testing::PutRecord(container, 0x0F, std::string(4, '\0'));
  ::hyleon::testing::ContainerEnd(container, 0);
  ::hyleon::testing::WriteFile(path, container);

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  {
    McapStreamWriter writer;
    writer.Open(fs, path, {.profile = "", .library = "hyleon"}, true);
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_1", 300, "appended"}));
    writer.Finish();
  }

  const auto file = ::hyleon::testing::ReadFile(path.c_str());
  const auto records = ContainerRecords(file);
  RequireDataEndCrc(file, RecordWithOpcode(records, 0x0F));
  const auto& attachment_index = RecordWithOpcode(records, 0x0A);
  const auto& kept_attachment = RecordAtOffset(records, ReadU64(attachment_index.payload, 0));
  REQUIRE((kept_attachment.opcode == 0x09));
  REQUIRE((ReadU64(attachment_index.payload, 8) ==
           kMcapRecordPrefixBytes + kept_attachment.payload.size()));
  REQUIRE((ReadU64(attachment_index.payload, 16) == 111));
  REQUIRE((ReadU64(attachment_index.payload, 24) == 222));
  REQUIRE((ReadU64(attachment_index.payload, 32) == 3));
  const auto attachment_name = ReadU32(attachment_index.payload, 40);
  REQUIRE((attachment_index.payload.compare(44, attachment_name, "blob.bin") == 0));
  const auto media_at = 44 + attachment_name;
  const auto media_bytes = ReadU32(attachment_index.payload, media_at);
  REQUIRE((attachment_index.payload.compare(media_at + 4, media_bytes,
                                            "application/octet-stream") == 0));
  const auto& metadata_index = RecordWithOpcode(records, 0x0D);
  const auto& kept_metadata = RecordAtOffset(records, ReadU64(metadata_index.payload, 0));
  REQUIRE((kept_metadata.opcode == 0x0C));
  REQUIRE((ReadU64(metadata_index.payload, 8) ==
           kMcapRecordPrefixBytes + kept_metadata.payload.size()));
  const auto metadata_name = ReadU32(metadata_index.payload, 16);
  REQUIRE((metadata_index.payload.compare(20, metadata_name, "session") == 0));
  StatisticsFields expected;
  expected.message_count = 1;
  expected.schema_count = 2;
  expected.channel_count = 2;
  expected.attachment_count = 1;
  expected.metadata_count = 1;
  expected.chunk_count = 1;
  RequireStatistics(RecordWithOpcode(records, 0x0B).payload, expected);
}

TEST_CASE("a negative log time is refused instead of written as a huge one", "[mcap_writer]") {
  const std::vector<McapMessage> messages = {
      SchemaMessage(kVideoSchema, {"/cam_0", 100, "first"}),
      SchemaMessage(kVideoSchema, {"/cam_0", -100, "second"})};
  REQUIRE_THROWS_AS(WriteMcap(messages, "", "hyleon"), duckdb::InvalidInputException);

  McapStreamWriter writer;
  REQUIRE_THROWS_AS(writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", -100, "second"})),
                    duckdb::InvalidInputException);
}

TEST_CASE("a negative publish time is refused instead of written as a huge one", "[mcap_writer]") {
  auto message = SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"});
  message.publish_time_ns = -100;
  REQUIRE_THROWS_AS(WriteMcap({message}, "", "hyleon"), duckdb::InvalidInputException);

  McapStreamWriter writer;
  REQUIRE_THROWS_AS(writer.Write(message), duckdb::InvalidInputException);
}

std::string ChunkedContainer(uint64_t message_count) {
  std::string inner;
  WriteU64(inner, 1);
  WriteU64(inner, 2);
  WriteU64(inner, 0);
  WriteU32(inner, 0);
  WriteU32(inner, 0);
  WriteU64(inner, 0);
  std::string out;
  out.append(ContainerStart("", "hyleon"));
  ::hyleon::common::WriteU8(out, 0x06);
  WriteU64(out, inner.size());
  out.append(inner);
  ::hyleon::common::WriteU8(out, 0x0F);
  WriteU64(out, 4);
  WriteU32(out, 0);
  std::string offsets;
  for (uint16_t channel = 0; channel < 2; channel++) {
    WriteLittleEndian(offsets, channel, 2);
    WriteU64(offsets, 0);
  }
  std::string statistics;
  WriteU64(statistics, message_count);
  WriteLittleEndian(statistics, 0, 2);
  WriteU32(statistics, 2);
  WriteU32(statistics, 0);
  WriteU32(statistics, 0);
  WriteU32(statistics, 1);
  WriteU64(statistics, 0);
  WriteU64(statistics, 0);
  WriteU32(statistics, static_cast<uint32_t>(offsets.size()));
  statistics.append(offsets);
  ::hyleon::common::WriteU8(out, 0x0B);
  WriteU64(out, statistics.size());
  out.append(statistics);
  return out;
}

void RequireLengthPrefixRefusal(const std::function<void()>& write, const std::string& field,
                                size_t size) {
  try {
    write();
    FAIL("the writer truncated the length prefix of " + field + " over 4 GiB");
  } catch (const InvalidInputException& error) {
    const auto text = std::string(error.what());
    REQUIRE((text.find(field) != std::string::npos));
    REQUIRE((text.find(std::to_string(size)) != std::string::npos));
    REQUIRE((text.find("4294967295") != std::string::npos));
  }
}

TEST_CASE("a string a length prefix cannot carry is refused instead of truncated",
          "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_length_prefix.mcap");
  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
  auto message = SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"});
  message.topic.assign(static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1, 't');
  RequireLengthPrefixRefusal([&]() { writer.Write(message); }, "channel topic",
                             message.topic.size());
  std::vector<McapMessage> messages;
  messages.emplace_back(SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"}));
  messages.back().schema_data.assign(static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1,
                                     'd');
  RequireLengthPrefixRefusal([&]() { WriteMcap(messages, "", "hyleon"); }, "schema data",
                             messages.back().schema_data.size());
}

TEST_CASE("a refused write leaves the stream writer ready for a valid message", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_length_prefix_reuse.mcap");
  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
  auto refused = SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"});
  refused.topic.assign(static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1, 't');
  REQUIRE_THROWS_AS(writer.Write(refused), InvalidInputException);
  writer.Write(SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"}));
  writer.Finish();
  bool statistics_seen = false;
  for (const auto& record : ContainerRecords(::hyleon::testing::ReadFile(path.c_str()))) {
    if (record.opcode != 0x0B) {
      continue;
    }
    const auto statistics = ReadStatistics(record.payload);
    REQUIRE((statistics.message_count == 1));
    REQUIRE((statistics.channel_count == 1));
    statistics_seen = true;
  }
  REQUIRE(statistics_seen);
}

TEST_CASE("a message sequence a uint32 never reaches is refused instead of wrapped",
          "[mcap_writer]") {
  constexpr uint64_t kFull = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1;
  const ScratchPath full("/tmp/hyleon_mcap_writer_sequence_full.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  WriteBytes(full, ChunkedContainer(kFull));
  McapStreamWriter writer;
  bool refused = false;
  std::string refusal;
  try {
    writer.Open(fs, full, {.profile = "", .library = "hyleon"}, true);
  } catch (const InvalidInputException& error) {
    refused = true;
    refusal = error.what();
  }
  INFO(refusal);
  REQUIRE(refused);
  REQUIRE((refusal.find(std::to_string(kFull)) != std::string::npos));

  const ScratchPath last("/tmp/hyleon_mcap_writer_sequence_last.mcap");
  WriteBytes(last, ChunkedContainer(kFull - 1));
  McapStreamWriter last_writer;
  REQUIRE_NOTHROW(last_writer.Open(fs, last, {.profile = "", .library = "hyleon"}, true));
}

TEST_CASE("a stream writer stops when every schema id is taken", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_schema_ids_full.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
  for (uint32_t id = 1; id <= std::numeric_limits<uint16_t>::max(); id++) {
    writer.DeclareSchema(static_cast<uint16_t>(id), "schema_" + std::to_string(id), "protobuf",
                         "\x08\x01");
  }
  auto message = SchemaMessage(kVideoSchema, {"/cam_0", 100, "payload"});
  message.schema_name = "schema_extra";
  try {
    writer.Write(message);
    FAIL("a stream writer wrapped the schema id of a 65536th schema");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("schema") != std::string::npos));
  }
}

TEST_CASE("a stream writer stops when every channel id is taken", "[mcap_writer]") {
  const ScratchPath path("/tmp/hyleon_mcap_writer_channel_ids_full.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, false);
  writer.DeclareSchema(1, "foxglove.CompressedVideo", "protobuf", "\x08\x01");
  for (uint32_t id = 1; id <= std::numeric_limits<uint16_t>::max(); id++) {
    writer.DeclareChannel(static_cast<uint16_t>(id), "/cam_" + std::to_string(id), 1, "protobuf",
                          {});
  }
  try {
    writer.Write(SchemaMessage(kVideoSchema, {"/cam_extra", 100, "payload"}));
    FAIL("a stream writer wrapped the channel id of a 65536th channel");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("channel") != std::string::npos));
  }
}

TEST_CASE("a buffer writer stops when every schema id is taken", "[mcap_writer]") {
  const auto count = static_cast<size_t>(std::numeric_limits<uint16_t>::max()) + 1;
  try {
    WriteMcap(MessagesWithFreshIds(count, true), "", "hyleon");
    FAIL("a buffer writer wrapped the schema id of a 65536th schema");
  } catch (const InvalidInputException& error) {
    const auto message = std::string(error.what());
    REQUIRE((message.find("schema") != std::string::npos));
    REQUIRE((message.find(std::to_string(count)) != std::string::npos));
  }
}

namespace {

class ThrowingOpenFileSystem : public FileSystem {
public:
  explicit ThrowingOpenFileSystem(const std::exception_ptr& failure) : failure_(&failure) {}

  [[nodiscard]] std::string GetName() const override {
    return "throwing";
  }

  bool CanHandleFile(const std::string& path) override {
    return StringUtil::StartsWith(path, "throwing://");
  }

  duckdb::unique_ptr<FileHandle> OpenFile(
      [[maybe_unused]] const std::string& path, [[maybe_unused]] FileOpenFlags flags,
      [[maybe_unused]] optional_ptr<FileOpener> opener) override {
    std::rethrow_exception(*failure_);
  }

private:
  const std::exception_ptr* failure_;
};

std::string WriterOpenOutcome(const std::exception_ptr& failure) {
  ThrowingOpenFileSystem fs(failure);
  try {
    static_cast<void>(::hyleon::testing::McapOpenForWriteSeam(fs, "throwing://out.mcap"));
  } catch (const std::exception& error) {
    return {error.what()};
  }
  return {};
}

}

TEST_CASE("a writer open keeps a cancelled query cancelled", "[mcap_writer]") {
  const auto error = WriterOpenOutcome(std::make_exception_ptr(duckdb::InterruptException()));
  REQUIRE((::hyleon::common::HyleonClassifyExceptionMessage(error).type ==
           duckdb::ExceptionType::INTERRUPT));
}

TEST_CASE("a writer open keeps an out of memory failure out of memory", "[mcap_writer]") {
  const auto error =
      WriterOpenOutcome(std::make_exception_ptr(duckdb::OutOfMemoryException("out of memory")));
  REQUIRE((::hyleon::common::HyleonClassifyExceptionMessage(error).type ==
           duckdb::ExceptionType::OUT_OF_MEMORY));
}

TEST_CASE("a writer open keeps an internal failure internal", "[mcap_writer]") {
  const auto error =
      WriterOpenOutcome(std::make_exception_ptr(duckdb::InternalException("the writer broke")));
  REQUIRE((::hyleon::common::HyleonClassifyExceptionMessage(error).type ==
           duckdb::ExceptionType::INTERNAL));
}

TEST_CASE("a writer open still reports an ordinary failure as invalid input", "[mcap_writer]") {
  const auto error =
      WriterOpenOutcome(std::make_exception_ptr(duckdb::OutOfRangeException("not a file name")));
  const auto classified = ::hyleon::common::HyleonClassifyExceptionMessage(error);
  REQUIRE((classified.type == duckdb::ExceptionType::INVALID_INPUT));
  REQUIRE((classified.message.find("cannot write throwing://out.mcap") == 0));
}

TEST_CASE("a buffer writer stops when every channel id is taken", "[mcap_writer]") {
  const auto count = static_cast<size_t>(std::numeric_limits<uint16_t>::max()) + 1;
  try {
    WriteMcap(MessagesWithFreshIds(count, false), "", "hyleon");
    FAIL("a buffer writer wrapped the channel id of a 65536th channel");
  } catch (const InvalidInputException& error) {
    const auto message = std::string(error.what());
    REQUIRE((message.find("channel") != std::string::npos));
    REQUIRE((message.find(std::to_string(count)) != std::string::npos));
  }
}

}
