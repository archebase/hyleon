#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"

namespace duckdb::hyleon::functions::mcap {

uint32_t McapSequence(uint64_t ordinal);

}

namespace duckdb::hyleon::functions::mcap::detail {

inline constexpr uint64_t kMessageHeaderBytes = 22;

void RequireMetadataLengths(const std::map<std::string, std::string>& metadata);
void RequireSchemaLengths(const std::string& name, const std::string& encoding,
                          const std::string& data);
void RequireChannelLengths(const std::string& topic, const std::string& message_encoding,
                           const std::map<std::string, std::string>& metadata);
void AppendMessageRecord(std::string& records, uint16_t channel_id, uint32_t sequence,
                         uint64_t log_time_ns, uint64_t publish_time_ns, std::string_view data);
std::string FrameRecord(uint8_t opcode, const std::string& payload);
uint64_t CheckedMessageTimeNs(int64_t value);

struct SchemaFields {
  std::string name;
  std::string encoding;
  std::string data;
};

std::string SchemaKey(const SchemaFields& schema);
std::string SchemaId(const McapMessage& message);

struct ChannelFields {
  std::string topic;
  std::string message_encoding;
  std::string schema_key;
  std::map<std::string, std::string> metadata;
};

std::string ChannelKey(const ChannelFields& channel);
std::string ChannelId(const McapMessage& message);

std::string SchemaPayload(uint16_t id, const SchemaFields& schema);
std::string SchemaPayload(uint16_t id, const McapMessage& message);

std::string ChannelPayload(uint16_t id, uint16_t schema_id, const std::string& topic,
                           const std::string& message_encoding,
                           const std::map<std::string, std::string>& metadata_entries);
std::string ChannelPayload(uint16_t id, uint16_t schema_id, const McapMessage& message);

struct MessageFields {
  uint16_t channel_id = 0;
  uint32_t sequence = 0;
  uint64_t log_time_ns = 0;
  uint64_t publish_time_ns = 0;
  std::string_view data;
};

std::string MessagePayload(const MessageFields& message);
std::string HeaderPayload(const std::string& profile, const std::string& library);

struct StatisticsTimes {
  uint64_t start_ns = 0;
  uint64_t end_ns = 0;
};

struct StatisticsSummary {
  uint16_t schema_count = 0;
  uint32_t channel_count = 0;
  uint32_t attachment_count = 0;
  uint32_t metadata_count = 0;
  uint32_t chunk_count = 0;
};

std::string StatisticsPayload(const std::map<uint16_t, uint64_t>& channel_counts,
                              const StatisticsTimes& times, const StatisticsSummary& summary);
std::string FooterPayload(uint64_t summary_start, uint64_t summary_offset_start);
std::string DataEndPayload(uint32_t data_section_crc);
std::string AttachmentIndexPayload(uint64_t offset, uint64_t length, const std::string& record);
std::string MetadataIndexPayload(uint64_t offset, uint64_t length, const std::string& record);

unique_ptr<FileHandle> OpenForWrite(FileSystem& fs, const std::string& path);
void TransferBytes(FileHandle& file, idx_t size, FileHandle* target, uint32_t* crc);
std::string ReadPayload(FileHandle& file, idx_t size, FileHandle* target);
void CheckMcapMagic(FileHandle& source, size_t size, const std::string& path);

}
