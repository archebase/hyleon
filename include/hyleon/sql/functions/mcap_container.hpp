#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon/storage/lance_storage.hpp"

namespace hyleon::sql {

using hyleon::storage::LanceObjectLocation;

struct McapRecord {
  enum class Kind : uint8_t { Header, Statistics, Schema, Channel, Message };

  Kind kind = Kind::Header;
  std::string_view profile;
  std::string_view library;
  uint64_t message_count = 0;
  uint16_t schema_id = 0;
  uint16_t channel_id = 0;
  std::string_view name;
  std::string_view topic;
  std::string_view message_encoding;
  uint64_t log_time_ns = 0;
  std::string_view payload;
  uint32_t sequence = 0;
  uint64_t publish_time_ns = 0;
  std::string_view schema_encoding;
  std::string_view schema_data;
  std::vector<std::pair<std::string, std::string>> metadata;
  uint64_t byte_offset = 0;
  uint64_t chunk_offset = 0;
};

void VisitMcapRecords(std::string_view file, const std::function<void(const McapRecord&)>& visit);

struct McapRecordWindow {
  uint64_t next_offset = 0;
  uint64_t required_bytes = 0;
  bool finished = false;
};

McapRecordWindow VisitMcapRecordWindow(
    std::string_view window, uint64_t window_offset, uint64_t file_size,
    const std::function<bool(const McapRecord&)>& visit,
    const std::function<void(uint64_t, uint64_t)>& on_chunk = {});

struct McapFooter {
  uint64_t summary_start = 0;
  uint64_t summary_offset_start = 0;
};

McapFooter ReadMcapFooter(std::string_view tail);

struct McapSchemaRecord {
  uint16_t schema_id = 0;
  std::string name;
  std::string encoding;
  std::string data;
};

struct McapChannelSummary {
  uint16_t channel_id = 0;
  uint16_t schema_id = 0;
  std::string topic;
  std::string message_encoding;
  std::string schema_name;
  uint64_t message_count = 0;
  std::vector<std::pair<std::string, std::string>> metadata;
};

struct McapTopic {
  uint16_t channel_id = 0;
  uint16_t schema_id = 0;
  std::string topic;
  std::string schema_name;
  std::string message_encoding;
  uint64_t message_count = 0;
  std::optional<uint64_t> first_log_time_ns;
  std::optional<uint64_t> last_log_time_ns;
};

struct McapChunkSummary {
  uint64_t message_start_time = 0;
  uint64_t message_end_time = 0;
  uint64_t chunk_start_offset = 0;
  uint64_t chunk_length = 0;
  std::string compression;
  std::vector<uint16_t> channels;
  std::vector<std::pair<uint16_t, uint64_t>> message_index_offsets;
  uint64_t message_index_length = 0;
};

struct McapSummary {
  std::string profile;
  std::string library;
  uint64_t message_count = 0;
  uint64_t start_time_ns = 0;
  uint64_t end_time_ns = 0;
  std::vector<McapSchemaRecord> schemas;
  std::vector<McapChannelSummary> channels;
  std::vector<McapChunkSummary> chunks;
  uint32_t attachment_count = 0;
  uint32_t metadata_count = 0;
  bool has_summary = false;
};

void IndexDataSection(const LanceObjectLocation& location, uint64_t object_size,
                      McapSummary& summary);

struct McapSummaryViews {
  std::string_view header;
  std::string_view summary;
  uint64_t object_size = 0;
};

McapSummary ReadMcapSummary(const McapSummaryViews& views);

void RequireWritableContainer(const McapSummary& summary, const std::string& where);

void VisitMcapChunkRecord(std::string_view record, uint64_t chunk_file_offset,
                          const std::function<void(const McapRecord&)>& visit);

struct McapChunkCursor {
  std::string records;
  uint64_t chunk_file_offset = 0;
  uint64_t next_offset = 0;
  bool finished = false;
};

void OpenMcapChunkCursor(std::string_view record, uint64_t chunk_file_offset,
                         McapChunkCursor& cursor);

void VisitMcapChunkCursor(McapChunkCursor& cursor,
                          const std::function<bool(const McapRecord&)>& visit);

std::vector<uint64_t> ReadMcapMessageIndex(std::string_view index, uint16_t expected_channel_id);

}
