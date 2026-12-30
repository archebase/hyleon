#include "catch.hpp"

#include <zstd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_format.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_payload_reader.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::ContainerEnd;
using ::hyleon::testing::ContainerStart;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ImageMessage;
using ::hyleon::testing::PutRecord;
using ::hyleon::testing::PutString;
using ::hyleon::testing::PutU16;
using ::hyleon::testing::PutU32;
using ::hyleon::testing::PutU64;
using ::hyleon::testing::ScratchPath;

struct ChunkRecordFields {
  uint64_t uncompressed_size = 0;
  std::string compression;
  std::string compressed;
};

std::string ChunkRecord(const ChunkRecordFields& fields) {
  std::string payload;
  PutU64(payload, 0);
  PutU64(payload, 0);
  PutU64(payload, fields.uncompressed_size);
  PutU32(payload, 0);
  PutString(payload, fields.compression);
  PutU64(payload, static_cast<uint64_t>(fields.compressed.size()));
  payload.append(fields.compressed);
  std::string record;
  PutRecord(record, 0x06, payload);
  return record;
}

std::string Lz4Frame(const std::string& block, bool stored) {
  std::string frame;
  PutU32(frame, 0x184D2204U);
  frame.push_back(static_cast<char>(0x60));
  frame.push_back(static_cast<char>(0x00));
  frame.push_back(static_cast<char>(0x00));
  const auto block_size = static_cast<uint32_t>(block.size()) | (stored ? 0x80000000U : 0U);
  PutU32(frame, block_size);
  frame.append(block);
  PutU32(frame, 0);
  return frame;
}

struct Lz4Block {
  std::string bytes;
  bool uncompressed = false;
};

std::string Lz4MultiBlockFrame(const std::vector<Lz4Block>& blocks, uint8_t flags) {
  std::string frame;
  PutU32(frame, 0x184D2204U);
  const uint8_t descriptor_flags = static_cast<uint8_t>(flags & 0x30U) | 0x40U;
  frame.push_back(static_cast<char>(descriptor_flags));
  frame.push_back(static_cast<char>(0x70));
  frame.push_back(static_cast<char>(0x00));
  for (const auto& block : blocks) {
    const auto size = static_cast<uint32_t>(block.bytes.size());
    const auto stored_bit = block.uncompressed ? 0x80000000U : 0U;
    PutU32(frame, size | stored_bit);
    frame.append(block.bytes);
    if ((flags & 0x10U) != 0) {
      PutU32(frame, 0x5A5A5A5AU);
    }
  }
  PutU32(frame, 0);
  if ((flags & 0x04U) != 0) {
    PutU32(frame, 0);
  }
  return frame;
}

std::string Lz4LiteralBlock(const std::string& literals) {
  std::string block;
  const auto nibble = static_cast<unsigned>(literals.size() < 15 ? literals.size() : 15);
  block.push_back(static_cast<char>(nibble << 4U));
  if (literals.size() >= 15) {
    size_t remaining = literals.size() - 15;
    while (remaining >= 255) {
      block.push_back(static_cast<char>(255));
      remaining -= 255;
    }
    block.push_back(static_cast<char>(remaining));
  }
  block.append(literals);
  return block;
}

std::string MessageRecord(uint16_t channel_id) {
  std::string payload;
  PutU16(payload, channel_id);
  PutU32(payload, 0);
  PutU64(payload, 1000);
  PutU64(payload, 1000);
  payload.append("{}");
  std::string record;
  PutRecord(record, 0x05, payload);
  return record;
}

std::string ZstdFrame(const std::string& input) {
  std::string compressed(duckdb_zstd::ZSTD_compressBound(input.size()), '\0');
  const auto written = duckdb_zstd::ZSTD_compress(compressed.data(), compressed.size(),
                                                  input.data(), input.size(), 3);
  REQUIRE((duckdb_zstd::ZSTD_isError(written) == 0U));
  compressed.resize(written);
  return compressed;
}

struct VisitedChunkRecord {
  duckdb::hyleon::functions::mcap::McapRecord::Kind kind =
      duckdb::hyleon::functions::mcap::McapRecord::Kind::Header;
  uint16_t channel_id = 0;
};

std::vector<VisitedChunkRecord> CollectChunkRecords(const std::string& record) {
  std::vector<VisitedChunkRecord> records;
  duckdb::hyleon::functions::mcap::VisitMcapChunkRecord(
      record, 0, [&](const duckdb::hyleon::functions::mcap::McapRecord& visited) {
        records.push_back(VisitedChunkRecord{visited.kind, visited.channel_id});
      });
  return records;
}

struct StatisticsFields {
  uint64_t message_count = 0;
  uint32_t attachment_count = 0;
  uint32_t metadata_count = 0;
};

std::string StatisticsPayload(const StatisticsFields& fields) {
  std::string payload;
  PutU64(payload, fields.message_count);
  PutU16(payload, 0);
  PutU32(payload, 0);
  PutU32(payload, fields.attachment_count);
  PutU32(payload, fields.metadata_count);
  PutU32(payload, 0);
  PutU64(payload, 0);
  PutU64(payload, 0);
  PutU32(payload, 0);
  return payload;
}

std::string ChunkIndexPayload(uint64_t chunk_start_offset, uint64_t chunk_length) {
  std::string payload;
  PutU64(payload, 0);
  PutU64(payload, 0);
  PutU64(payload, chunk_start_offset);
  PutU64(payload, chunk_length);
  PutU32(payload, 0);
  PutU64(payload, 0);
  PutString(payload, "");
  PutU64(payload, 0);
  PutU64(payload, 0);
  return payload;
}

std::string ChunkIndexWithMessageIndexPayload(uint64_t chunk_start_offset, uint64_t chunk_length,
                                              uint64_t message_index_offset,
                                              uint64_t message_index_length) {
  std::string payload;
  PutU64(payload, 0);
  PutU64(payload, 0);
  PutU64(payload, chunk_start_offset);
  PutU64(payload, chunk_length);
  std::string offsets;
  PutU16(offsets, 1);
  PutU64(offsets, message_index_offset);
  PutU32(payload, static_cast<uint32_t>(offsets.size()));
  payload.append(offsets);
  PutU64(payload, message_index_length);
  PutString(payload, "");
  PutU64(payload, 0);
  PutU64(payload, 0);
  return payload;
}

void PutU64At(std::string& out, std::size_t offset, uint64_t value) {
  ::hyleon::common::bytes::WriteU64At(out.data(), offset, ::hyleon::common::bytes::ByteSwap(value));
}

struct ChunkIndexContainer {
  std::string bytes;
  std::size_t chunk_offset_position = 0;
  std::size_t chunk_length_position = 0;
};

ChunkIndexContainer MakeChunkIndexContainer() {
  ChunkIndexContainer container;
  auto& out = container.bytes;
  out = ContainerStart("", "hand-crafted");
  const auto chunk_start = static_cast<uint64_t>(out.size());
  const auto message = MessageRecord(1);
  const auto chunk =
      ChunkRecord({.uncompressed_size = message.size(), .compression = "", .compressed = message});
  out.append(chunk);
  const auto summary_start = static_cast<uint64_t>(out.size());
  PutRecord(out, 0x08, ChunkIndexPayload(chunk_start, chunk.size()));
  container.chunk_offset_position = summary_start + 1 + 8 + 16;
  container.chunk_length_position = summary_start + 1 + 8 + 24;
  ContainerEnd(out, summary_start);
  return container;
}

std::string AttachmentPayload() {
  std::string payload;
  PutU64(payload, 0);
  PutU64(payload, 0);
  PutString(payload, "attachment.bin");
  PutString(payload, "application/octet-stream");
  PutU32(payload, 4);
  payload.append("data");
  PutU32(payload, 0);
  return payload;
}

std::string MetadataPayload() {
  std::string payload;
  PutString(payload, "name");
  std::string entries;
  PutString(entries, "key");
  PutString(entries, "value");
  PutU32(payload, static_cast<uint32_t>(entries.size()));
  payload.append(entries);
  return payload;
}

[[maybe_unused]] std::string HandCraftedContainer(uint32_t attachment_count,
                                                  uint32_t metadata_count,
                                                  bool with_attachment_record,
                                                  bool with_metadata_record) {
  std::string out = ContainerStart("", "hand-crafted");
  if (with_attachment_record) {
    PutRecord(out, 0x09, AttachmentPayload());
  }
  if (with_metadata_record) {
    PutRecord(out, 0x0C, MetadataPayload());
  }
  const auto summary_start = static_cast<uint64_t>(out.size());
  PutRecord(
      out, 0x0B,
      StatisticsPayload({.attachment_count = attachment_count, .metadata_count = metadata_count}));
  ContainerEnd(out, summary_start);
  return out;
}

std::string TruncatedStatisticsContainer() {
  std::string out = ContainerStart("", "hand-crafted");
  PutRecord(out, 0x09, AttachmentPayload());
  const auto summary_start = static_cast<uint64_t>(out.size());
  auto statistics = StatisticsPayload({.attachment_count = 1});
  statistics.resize(statistics.size() - 8);
  PutRecord(out, 0x0B, statistics);
  ContainerEnd(out, summary_start);
  return out;
}

std::string PlainContainer() {
  const std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages(
      2, ImageMessage({.message_encoding = "json", .log_time_ns = 1000000000LL, .data = "{}"}));
  return duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon");
}

duckdb::unique_ptr<duckdb::QueryResult> Query(const std::string& sql, duckdb::DuckDB& engine) {
  duckdb::Connection session(engine);
  return session.Query(sql);
}

bool SummaryRefusalNames(const duckdb::hyleon::functions::mcap::McapSummary& summary,
                         const std::string& needle) {
  try {
    duckdb::hyleon::functions::mcap::RequireWritableContainer(summary, "mcap_messages");
  } catch (const std::exception& error) {
    return std::string(error.what()).find(needle) != std::string::npos;
  }
  return false;
}

}

TEST_CASE("a container that carries records we cannot write back is refused",
          "[mcap_container_guard]") {
  EngineFixture fixture;

  SECTION("a summary that carries attachments is refused, and the message names them") {
    duckdb::hyleon::functions::mcap::McapSummary summary;
    summary.has_summary = true;
    summary.attachment_count = 1;
    REQUIRE(SummaryRefusalNames(summary, "attachment"));
  }

  SECTION("a summary that carries metadata records is refused, and the message names them") {
    duckdb::hyleon::functions::mcap::McapSummary summary;
    summary.has_summary = true;
    summary.metadata_count = 2;
    REQUIRE(SummaryRefusalNames(summary, "metadata"));
  }

  SECTION("a plain summary passes the guard") {
    duckdb::hyleon::functions::mcap::McapSummary summary;
    summary.has_summary = true;
    REQUIRE_NOTHROW(
        duckdb::hyleon::functions::mcap::RequireWritableContainer(summary, "mcap_messages"));
  }

  SECTION("a container whose summary carries attachments refuses the copy") {
    const ScratchPath source("/tmp/hyleon_mcap_guard_attachment.mcap");
    const ScratchPath target("/tmp/hyleon_mcap_guard_attachment_copy.mcap");
    WriteFile(source, HandCraftedContainer(1, 0, true, false));
    auto result = Query(
        "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, "
        "data)) TO '" +
            target + "' (FORMAT mcap, SOURCE '" + source + "')",
        fixture.Engine());
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("attachment") != std::string::npos));
    source.Remove();
  }

  SECTION("a container with a truncated statistics record is refused") {
    const ScratchPath source("/tmp/hyleon_mcap_guard_truncated_statistics.mcap");
    const ScratchPath target("/tmp/hyleon_mcap_guard_truncated_copy.mcap");
    const auto container = TruncatedStatisticsContainer();
    REQUIRE((static_cast<uint8_t>(container[FooterOffset(container)]) == 0x02));
    WriteFile(source, container);
    auto result = Query(
        "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, "
        "data)) TO '" +
            target + "' (FORMAT mcap, SOURCE '" + source + "')",
        fixture.Engine());
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("summary record 0x0b is malformed") != std::string::npos));
    REQUIRE(!std::ifstream(target).good());
    source.Remove();
  }

  SECTION("a container without a summary section still reads through the whole file") {
    const ScratchPath path("/tmp/hyleon_mcap_guard_no_summary.mcap");
    const auto plain = PlainContainer();
    REQUIRE((static_cast<uint8_t>(plain[FooterOffset(plain)]) == 0x02));
    WriteFile(path, WithoutSummaryPointer(plain));
    auto result =
        Query("SELECT count(*), min(topic) FROM mcap_messages('" + path + "')", fixture.Engine());
    REQUIRE((!result->HasError()));
    auto chunk = result->Fetch();
    REQUIRE((chunk != nullptr));
    REQUIRE((chunk->GetValue(0, 0).ToString() == "2"));
    REQUIRE((!chunk->GetValue(1, 0).ToString().empty()));
  }

  SECTION("a finished container the engine wrote still reads") {
    const ScratchPath path("/tmp/hyleon_mcap_guard_plain.mcap");
    WriteFile(path, PlainContainer());
    auto result = Query("SELECT count(*) FROM mcap_messages('" + path + "')", fixture.Engine());
    REQUIRE((!result->HasError()));
    auto chunk = result->Fetch();
    REQUIRE((chunk != nullptr));
    REQUIRE((chunk->GetValue(0, 0).ToString() == "2"));
  }
}

TEST_CASE("a summary is only read when every record in it is intact", "[mcap_container_guard]") {
  SECTION("a statistics record that stops before its times is refused") {
    auto statistics = StatisticsPayload({.attachment_count = 1});
    statistics.resize(statistics.size() - 8);
    std::string summary;
    PutRecord(summary, 0x0B, statistics);
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = 1ULL << 20U}),
                      duckdb::InvalidInputException);
  }

  SECTION("a summary that ends in bytes too short for a record header is refused") {
    std::string summary;
    PutRecord(summary, 0x0B, StatisticsPayload({.message_count = 1}));
    summary.append(4, '\0');
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = 1ULL << 20U}),
                      duckdb::InvalidInputException);
  }

  SECTION("a statistics record that carries counts and times still reports them") {
    std::string payload;
    PutU64(payload, 3);
    PutU16(payload, 0);
    PutU32(payload, 0);
    PutU32(payload, 1);
    PutU32(payload, 2);
    PutU32(payload, 0);
    PutU64(payload, 1000);
    PutU64(payload, 2000);
    PutU32(payload, 0);
    std::string summary;
    PutRecord(summary, 0x0B, payload);
    const auto parsed = duckdb::hyleon::functions::mcap::ReadMcapSummary(
        {.header = "", .summary = summary, .object_size = 1ULL << 20U});
    REQUIRE((parsed.message_count == 3));
    REQUIRE((parsed.attachment_count == 1));
    REQUIRE((parsed.metadata_count == 2));
    REQUIRE((parsed.start_time_ns == 1000));
    REQUIRE((parsed.end_time_ns == 2000));
  }
}

TEST_CASE("a chunk index that leaves the object is refused", "[mcap_container_guard]") {
  constexpr uint64_t kObjectSize = 1ULL << 20U;

  SECTION("a chunk that starts past the end of the object is refused") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexPayload(kObjectSize + 1, 16));
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = kObjectSize}),
                      duckdb::InvalidInputException);
  }

  SECTION("a chunk whose length runs past the end of the object is refused") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexPayload(1024, kObjectSize));
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = kObjectSize}),
                      duckdb::InvalidInputException);
  }

  SECTION("a chunk whose offset and length wrap 64 bits is refused") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexPayload(UINT64_MAX - 8, 64));
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = kObjectSize}),
                      duckdb::InvalidInputException);
  }

  SECTION("a chunk that ends exactly at the end of the object still parses") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexPayload(kObjectSize - 512, 512));
    const auto parsed = duckdb::hyleon::functions::mcap::ReadMcapSummary(
        {.header = "", .summary = summary, .object_size = kObjectSize});
    REQUIRE((parsed.chunks.size() == 1));
    REQUIRE((parsed.chunks[0].chunk_start_offset == kObjectSize - 512));
    REQUIRE((parsed.chunks[0].chunk_length == 512));
  }
}

TEST_CASE("a chunk index whose message index leaves the object is refused",
          "[mcap_container_guard]") {
  constexpr uint64_t kObjectSize = 1ULL << 20U;

  SECTION("a message index window that runs past the end of the object is refused") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexWithMessageIndexPayload(1024, 16, 2048, kObjectSize));
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = kObjectSize}),
                      duckdb::InvalidInputException);
  }

  SECTION("a message index whose offset starts past the object is refused") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexWithMessageIndexPayload(1024, 16, kObjectSize + 1, 16));
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = kObjectSize}),
                      duckdb::InvalidInputException);
  }

  SECTION("a message index that wraps 64 bits is refused") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexWithMessageIndexPayload(1024, 16, UINT64_MAX - 8, 64));
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapSummary(
                          {.header = "", .summary = summary, .object_size = kObjectSize}),
                      duckdb::InvalidInputException);
  }

  SECTION("a message index that stays inside the object still parses") {
    std::string summary;
    PutRecord(summary, 0x08, ChunkIndexWithMessageIndexPayload(1024, 16, kObjectSize - 512, 512));
    const auto parsed = duckdb::hyleon::functions::mcap::ReadMcapSummary(
        {.header = "", .summary = summary, .object_size = kObjectSize});
    REQUIRE((parsed.chunks.size() == 1));
    REQUIRE((parsed.chunks[0].message_index_length == 512));
  }
}

TEST_CASE("a container whose chunk index leaves the object is refused before the chunk is read",
          "[mcap_container_guard]") {
  EngineFixture fixture;

  SECTION("a chunk index that wraps 64 bits is refused") {
    auto container = MakeChunkIndexContainer();
    PutU64At(container.bytes, container.chunk_offset_position, UINT64_MAX - 8);
    PutU64At(container.bytes, container.chunk_length_position, 64);
    const ScratchPath path("/tmp/hyleon_mcap_guard_chunk_wrap.mcap");
    WriteFile(path, container.bytes);
    auto result = Query("SELECT count(*) FROM mcap_messages('" + path + "')", fixture.Engine());
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("does not fit in the") != std::string::npos));
  }

  SECTION("a chunk index that runs past the end of the object is refused") {
    auto container = MakeChunkIndexContainer();
    PutU64At(container.bytes, container.chunk_length_position, 1ULL << 40U);
    const ScratchPath path("/tmp/hyleon_mcap_guard_chunk_past_end.mcap");
    WriteFile(path, container.bytes);
    auto result = Query("SELECT count(*) FROM mcap_messages('" + path + "')", fixture.Engine());
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("does not fit in the") != std::string::npos));
  }

  SECTION("a chunk index that stays inside the object still reads") {
    auto container = MakeChunkIndexContainer();
    const ScratchPath path("/tmp/hyleon_mcap_guard_chunk_inside.mcap");
    WriteFile(path, container.bytes);
    auto result = Query("SELECT count(*) FROM mcap_messages('" + path + "')", fixture.Engine());
    REQUIRE((!result->HasError()));
    auto chunk = result->Fetch();
    REQUIRE((chunk != nullptr));
    REQUIRE((chunk->GetValue(0, 0).ToString() == "1"));
  }
}

namespace {

bool AcceptEveryChunk(
    [[maybe_unused]] const duckdb::hyleon::functions::mcap::McapChunkSummary& chunk) {
  return true;
}

void VerifyChunkWindowOffsetWrapRefused() {
  duckdb::hyleon::functions::mcap::McapSummary summary;
  duckdb::hyleon::functions::mcap::McapChunkSummary chunk;
  chunk.chunk_start_offset = UINT64_MAX - 8;
  chunk.chunk_length = 64;
  summary.chunks.push_back(chunk);
  REQUIRE_THROWS_AS(
      duckdb::hyleon::functions::mcap::McapChunkWindows::Build(summary.chunks, AcceptEveryChunk),
      duckdb::InvalidInputException);
}

void VerifyChunkWindowLengthOverflowRefused() {
  duckdb::hyleon::functions::mcap::McapSummary summary;
  duckdb::hyleon::functions::mcap::McapChunkSummary chunk;
  chunk.chunk_length = 1ULL << 63U;
  summary.chunks.push_back(chunk);
  summary.chunks.push_back(chunk);
  REQUIRE_THROWS_AS(
      duckdb::hyleon::functions::mcap::McapChunkWindows::Build(summary.chunks, AcceptEveryChunk),
      duckdb::InvalidInputException);
}

void VerifyChunksOutsideWindowRejected(
    const duckdb::hyleon::functions::mcap::McapChunkWindows& windows) {
  duckdb::hyleon::functions::mcap::McapChunkWindows::Slice slice;
  duckdb::hyleon::functions::mcap::McapChunkSummary far;
  far.chunk_start_offset = 8192;
  far.chunk_length = 10;
  REQUIRE(!windows.Locate(far, slice));

  duckdb::hyleon::functions::mcap::McapChunkSummary wrapped;
  wrapped.chunk_start_offset = 4096;
  wrapped.chunk_length = UINT64_MAX;
  REQUIRE(!windows.Locate(wrapped, slice));

  duckdb::hyleon::functions::mcap::McapChunkSummary tail;
  tail.chunk_start_offset = 4190;
  tail.chunk_length = 10;
  REQUIRE(!windows.Locate(tail, slice));
}

void VerifyChunkInsideWindowLocated(
    const duckdb::hyleon::functions::mcap::McapChunkWindows& windows) {
  duckdb::hyleon::functions::mcap::McapChunkWindows::Slice slice;
  duckdb::hyleon::functions::mcap::McapChunkSummary inside;
  inside.chunk_start_offset = 4106;
  inside.chunk_length = 20;
  REQUIRE(windows.Locate(inside, slice));
  REQUIRE((slice.window_offset == 4096));
  REQUIRE((slice.window_length == 100));
  REQUIRE((slice.position == 10));
  REQUIRE((slice.length == 20));
}

}

TEST_CASE("chunk windows refuse bounds that wrap 64 bits", "[mcap_container_guard]") {
  SECTION("a chunk whose offset and length wrap 64 bits is refused") {
    VerifyChunkWindowOffsetWrapRefused();
  }

  SECTION("chunks whose lengths overflow the needed byte count are refused") {
    VerifyChunkWindowLengthOverflowRefused();
  }

  SECTION("a chunk that leaves the merged window is not located") {
    duckdb::hyleon::functions::mcap::McapSummary summary;
    duckdb::hyleon::functions::mcap::McapChunkSummary chunk;
    chunk.chunk_start_offset = 4096;
    chunk.chunk_length = 100;
    summary.chunks.push_back(chunk);
    const auto windows =
        duckdb::hyleon::functions::mcap::McapChunkWindows::Build(summary.chunks, AcceptEveryChunk);

    VerifyChunksOutsideWindowRejected(windows);
    VerifyChunkInsideWindowLocated(windows);
  }
}

TEST_CASE("a chunk is decompressed within the size it declares", "[mcap_container_guard]") {
  SECTION("a zstd chunk that declares a petabyte is refused as invalid input") {
    const auto record = ChunkRecord({.uncompressed_size = 0x4000000000000ULL,
                                     .compression = "zstd",
                                     .compressed = std::string(1, '\0')});
    REQUIRE_THROWS_AS(CollectChunkRecords(record), duckdb::InvalidInputException);
  }

  SECTION("an lz4 chunk that expands past its declared size is refused") {
    const auto record =
        ChunkRecord({.uncompressed_size = 8,
                     .compression = "lz4",
                     .compressed = Lz4Frame(Lz4LiteralBlock(std::string(4096, 'a')), false)});
    REQUIRE_THROWS_AS(CollectChunkRecords(record), duckdb::InvalidInputException);
  }

  SECTION("a zstd chunk that expands past its declared size is refused") {
    const auto message = MessageRecord(9);
    const auto record = ChunkRecord({.uncompressed_size = message.size() - 1,
                                     .compression = "zstd",
                                     .compressed = ZstdFrame(message)});
    REQUIRE_THROWS_AS(CollectChunkRecords(record), duckdb::InvalidInputException);
  }

  SECTION("an uncompressed chunk that carries fewer bytes than it declares is refused") {
    const auto message = MessageRecord(5);
    const auto record = ChunkRecord(
        {.uncompressed_size = message.size() + 4, .compression = "", .compressed = message});
    REQUIRE_THROWS_AS(CollectChunkRecords(record), duckdb::InvalidInputException);
  }

  SECTION("an uncompressed chunk that carries more bytes than it declares is refused") {
    const auto message = MessageRecord(6);
    const auto record = ChunkRecord(
        {.uncompressed_size = message.size() - 1, .compression = "", .compressed = message});
    REQUIRE_THROWS_AS(CollectChunkRecords(record), duckdb::InvalidInputException);
  }

  SECTION("an uncompressed chunk that matches its declared size still yields its records") {
    const auto message = MessageRecord(2);
    const auto record = ChunkRecord(
        {.uncompressed_size = message.size(), .compression = "", .compressed = message});
    const auto records = CollectChunkRecords(record);
    REQUIRE((records.size() == 1));
    REQUIRE((records[0].kind == duckdb::hyleon::functions::mcap::McapRecord::Kind::Message));
    REQUIRE((records[0].channel_id == 2));
  }

  SECTION("a stored lz4 chunk still yields its records") {
    const auto message = MessageRecord(3);
    const auto record = ChunkRecord({.uncompressed_size = message.size(),
                                     .compression = "lz4",
                                     .compressed = Lz4Frame(message, true)});
    const auto records = CollectChunkRecords(record);
    REQUIRE((records.size() == 1));
    REQUIRE((records[0].kind == duckdb::hyleon::functions::mcap::McapRecord::Kind::Message));
    REQUIRE((records[0].channel_id == 3));
  }

  SECTION("a zstd chunk still yields its records") {
    const auto message = MessageRecord(7);
    const auto record = ChunkRecord({.uncompressed_size = message.size(),
                                     .compression = "zstd",
                                     .compressed = ZstdFrame(message)});
    const auto records = CollectChunkRecords(record);
    REQUIRE((records.size() == 1));
    REQUIRE((records[0].kind == duckdb::hyleon::functions::mcap::McapRecord::Kind::Message));
    REQUIRE((records[0].channel_id == 7));
  }
}

TEST_CASE("an lz4 frame is decoded block by block", "[mcap_container_guard]") {
  const auto first = MessageRecord(4);
  const auto second = MessageRecord(5);
  const auto total = first.size() + second.size();
  const std::vector<Lz4Block> blocks = {{.bytes = first, .uncompressed = true},
                                        {.bytes = Lz4LiteralBlock(second), .uncompressed = false}};

  SECTION("a stored block is copied although it starts with the same bit as a compressed one") {
    const auto records =
        CollectChunkRecords(ChunkRecord({.uncompressed_size = total,
                                         .compression = "lz4",
                                         .compressed = Lz4MultiBlockFrame(blocks, 0x60)}));
    REQUIRE((records.size() == 2));
    REQUIRE((records[0].channel_id == 4));
    REQUIRE((records[1].channel_id == 5));
  }

  SECTION("a frame that declares its content size in the header is decoded") {
    const auto records =
        CollectChunkRecords(ChunkRecord({.uncompressed_size = total,
                                         .compression = "lz4",
                                         .compressed = Lz4MultiBlockFrame(blocks, 0x68)}));
    REQUIRE((records.size() == 2));
    REQUIRE((records[1].channel_id == 5));
  }

  SECTION("a frame whose blocks carry a checksum each is decoded block by block") {
    const auto records =
        CollectChunkRecords(ChunkRecord({.uncompressed_size = total,
                                         .compression = "lz4",
                                         .compressed = Lz4MultiBlockFrame(blocks, 0x70)}));
    REQUIRE((records.size() == 2));
    REQUIRE((records[0].channel_id == 4));
  }

  SECTION("a frame whose last block checksum the payload cuts off is refused") {
    const std::vector<Lz4Block> stored = {{.bytes = first, .uncompressed = true}};
    auto compressed = Lz4MultiBlockFrame(stored, 0x70);
    compressed.resize(compressed.size() - 4);
    REQUIRE_THROWS_AS(
        CollectChunkRecords(ChunkRecord(
            {.uncompressed_size = first.size(), .compression = "lz4", .compressed = compressed})),
        duckdb::InvalidInputException);
  }

  SECTION("frames that together carry more bytes than the chunk declares are refused") {
    const std::vector<Lz4Block> stored = {{.bytes = first, .uncompressed = true}};
    const std::vector<Lz4Block> literal = {
        {.bytes = Lz4LiteralBlock(second), .uncompressed = false}};
    const auto record = ChunkRecord(
        {.uncompressed_size = total - 1,
         .compression = "lz4",
         .compressed = Lz4MultiBlockFrame(stored, 0x60) + Lz4MultiBlockFrame(literal, 0x60)});
    REQUIRE_THROWS_AS(CollectChunkRecords(record), duckdb::InvalidInputException);
  }
}

struct WindowRecord {
  duckdb::hyleon::functions::mcap::McapRecord::Kind kind =
      duckdb::hyleon::functions::mcap::McapRecord::Kind::Header;
  uint64_t byte_offset = 0;
  uint64_t chunk_offset = 0;
  uint16_t channel_id = 0;
  uint64_t payload_size = 0;
  uint64_t log_time_ns = 0;
  uint32_t sequence = 0;
  std::string topic;
};

WindowRecord Summarise(const duckdb::hyleon::functions::mcap::McapRecord& record) {
  return WindowRecord{record.kind,
                      record.byte_offset,
                      record.chunk_offset,
                      record.channel_id,
                      static_cast<uint64_t>(record.payload.size()),
                      record.log_time_ns,
                      record.sequence,
                      std::string(record.topic)};
}

struct WindowWalk {
  std::vector<WindowRecord> records;
  size_t windows = 0;
  bool saw_required = false;
};

WindowWalk WalkInWindows(const std::string& file, uint64_t window_bytes) {
  WindowWalk walk;
  duckdb::hyleon::functions::mcap::McapRecordWindow progress;
  uint64_t offset = 0;
  for (size_t round = 0; round < file.size() + 2 && !progress.finished; round++) {
    auto length = window_bytes;
    if (progress.required_bytes > length) {
      length = progress.required_bytes;
    }
    const auto remaining = file.size() - offset;
    if (length > remaining) {
      length = remaining;
    }
    const auto window = file.substr(offset, length);
    progress = duckdb::hyleon::functions::mcap::VisitMcapRecordWindow(
        window, offset, file.size(),
        [&](const duckdb::hyleon::functions::mcap::McapRecord& record) {
          walk.records.push_back(Summarise(record));
          return true;
        });
    walk.windows++;
    if (progress.required_bytes > 0) {
      walk.saw_required = true;
    }
    offset = progress.next_offset;
  }
  return walk;
}

void RequireSameRecord(const std::vector<WindowRecord>& whole, size_t index,
                       const WindowRecord& walked) {
  const WindowRecord& expected = whole[index];
  REQUIRE((walked.kind == expected.kind));
  REQUIRE((walked.byte_offset == expected.byte_offset));
  REQUIRE((walked.chunk_offset == expected.chunk_offset));
  REQUIRE((walked.channel_id == expected.channel_id));
  REQUIRE((walked.payload_size == expected.payload_size));
  REQUIRE((walked.log_time_ns == expected.log_time_ns));
  REQUIRE((walked.sequence == expected.sequence));
  REQUIRE((walked.topic == expected.topic));
}

void RequireSameRecords(const std::vector<WindowRecord>& whole, const WindowWalk& walked) {
  REQUIRE((walked.records.size() == whole.size()));
  for (size_t index = 0; index < walked.records.size(); index++) {
    RequireSameRecord(whole, index, walked.records[index]);
  }
}

TEST_CASE("a chunkless container yields the same records window by window",
          "[mcap_container_guard]") {
  const auto container = WithoutSummaryPointer(PlainContainer());

  std::vector<WindowRecord> whole;
  duckdb::hyleon::functions::mcap::VisitMcapRecords(
      container, [&](const duckdb::hyleon::functions::mcap::McapRecord& record) {
        whole.push_back(Summarise(record));
      });
  REQUIRE(!whole.empty());

  for (const uint64_t window_bytes : {7ULL, 37ULL}) {
    const auto walk = WalkInWindows(container, window_bytes);
    RequireSameRecords(whole, walk);
    REQUIRE((walk.windows > 1));
    REQUIRE(walk.saw_required);
  }

  const auto whole_window = WalkInWindows(container, container.size());
  RequireSameRecords(whole, whole_window);
  REQUIRE((whole_window.windows == 1));
}

TEST_CASE("the container format constants match the records the helpers lay down",
          "[mcap_container_guard]") {
  using duckdb::hyleon::functions::mcap::kMcapFooterAndMagicBytes;
  using duckdb::hyleon::functions::mcap::kMcapFooterRecordBytes;
  using duckdb::hyleon::functions::mcap::kMcapMagic;
  using duckdb::hyleon::functions::mcap::kMcapMagicBytes;
  using duckdb::hyleon::functions::mcap::kMcapOpFooter;
  using duckdb::hyleon::functions::mcap::kMcapRecordPrefixBytes;

  const auto container = PlainContainer();
  REQUIRE((container.compare(0, kMcapMagicBytes, kMcapMagic.data(), kMcapMagicBytes) == 0));
  REQUIRE((container.compare(container.size() - kMcapMagicBytes, kMcapMagicBytes, kMcapMagic.data(),
                             kMcapMagicBytes) == 0));
  REQUIRE((FooterOffset(container) == container.size() - kMcapFooterAndMagicBytes));
  REQUIRE((static_cast<uint8_t>(container[FooterOffset(container)]) == kMcapOpFooter));

  const auto records = ::hyleon::testing::ContainerRecords(container);
  REQUIRE(!records.empty());
  const auto& footer = records.back();
  REQUIRE((footer.opcode == kMcapOpFooter));
  REQUIRE((footer.offset == FooterOffset(container)));
  const auto footer_record_bytes = footer.payload.size() + kMcapRecordPrefixBytes;
  const auto magic_and_footer = kMcapMagicBytes + kMcapFooterRecordBytes;
  REQUIRE((footer.offset + footer_record_bytes + kMcapMagicBytes == container.size()));
  REQUIRE((footer.offset + magic_and_footer == container.size()));
}

namespace {

void RequireRejectsCutPayloads(const std::string& payload) {
  using duckdb::InvalidInputException;
  using duckdb::hyleon::functions::mcap::McapPayloadReader;
  for (size_t size = 0; size < 8; size++) {
    const std::string prefix(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(size));
    REQUIRE_THROWS_AS(McapPayloadReader(prefix).U64(), InvalidInputException);
  }
}

}

TEST_CASE("the payload reader walks length-prefixed fields and refuses a cut payload",
          "[mcap_container_guard]") {
  using duckdb::hyleon::functions::mcap::McapPayloadReader;

  std::string payload;
  PutU16(payload, 7);
  PutU32(payload, 42);
  PutU64(payload, 0x123456789ABCDEF0ULL);
  PutString(payload, "topic");
  PutString(payload, "");

  McapPayloadReader reader(payload);
  REQUIRE((reader.Remaining() == payload.size()));
  REQUIRE((reader.U16() == 7));
  REQUIRE((reader.U32() == 42));
  REQUIRE((reader.U64() == 0x123456789ABCDEF0ULL));
  REQUIRE((reader.String() == "topic"));
  REQUIRE((reader.String().empty()));
  REQUIRE((reader.Remaining() == 0));
  REQUIRE((reader.Rest().empty()));

  RequireRejectsCutPayloads(payload);

  std::string ragged;
  PutString(ragged, "value");
  ragged.pop_back();
  REQUIRE_THROWS_AS(McapPayloadReader(ragged).String(), duckdb::InvalidInputException);
}

TEST_CASE("a record prefix reads one opcode and one length, or nothing at all",
          "[mcap_container_guard]") {
  using duckdb::hyleon::functions::mcap::kMcapOpMessage;
  using duckdb::hyleon::functions::mcap::kMcapOpSchema;
  using duckdb::hyleon::functions::mcap::kMcapRecordPrefixBytes;
  using duckdb::hyleon::functions::mcap::McapRecordPrefix;
  using duckdb::hyleon::functions::mcap::TryReadMcapRecordPrefix;

  std::string bytes;
  PutU64(bytes, 0);
  bytes.insert(bytes.begin(), static_cast<char>(kMcapOpMessage));

  McapRecordPrefix prefix;
  REQUIRE((TryReadMcapRecordPrefix(bytes, 0, prefix)));
  REQUIRE((prefix.opcode == kMcapOpMessage));
  REQUIRE((prefix.length == 0));

  std::string framed;
  PutRecord(framed, kMcapOpSchema, "payload");
  REQUIRE((TryReadMcapRecordPrefix(framed, 0, prefix)));
  REQUIRE((prefix.opcode == kMcapOpSchema));
  REQUIRE((prefix.length == 7));

  REQUIRE((!TryReadMcapRecordPrefix(framed, framed.size(), prefix)));
  REQUIRE((!TryReadMcapRecordPrefix(framed, framed.size() + 1, prefix)));
  REQUIRE((!TryReadMcapRecordPrefix(framed.substr(0, kMcapRecordPrefixBytes - 1), 0, prefix)));
}
