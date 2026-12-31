#include "detail/mcap_writer_records.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/sql/functions/mcap_format.hpp"
#include "hyleon/sql/functions/mcap_payload_reader.hpp"
#include "hyleon/sql/functions/mcap_writer.hpp"
#include "hyleon/storage/io/io_transfer.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace ::hyleon::common;

namespace hyleon::sql {

void RequireMetadataLengths(const std::map<std::string, std::string>& metadata) {
  for (const auto& entry : metadata) {
    MakeU32(entry.first.size(), "channel metadata key");
    MakeU32(entry.second.size(), "channel metadata value");
  }
}

void RequireSchemaLengths(const std::string& name, const std::string& encoding,
                          const std::string& data) {
  MakeU32(name.size(), "schema name");
  MakeU32(encoding.size(), "schema encoding");
  MakeU32(data.size(), "schema data");
}

void RequireChannelLengths(const std::string& topic, const std::string& message_encoding,
                           const std::map<std::string, std::string>& metadata) {
  MakeU32(topic.size(), "channel topic");
  MakeU32(message_encoding.size(), "channel message encoding");
  RequireMetadataLengths(metadata);
}

void AppendMessageRecord(std::string& records, uint16_t channel_id, uint32_t sequence,
                         uint64_t log_time_ns, uint64_t publish_time_ns, std::string_view data) {
  WriteU8(records, kMcapOpMessage);
  WriteU64(records, kMessageHeaderBytes + data.size());
  WriteLittleEndian(records, channel_id, 2);
  WriteU32(records, sequence);
  WriteU64(records, log_time_ns);
  WriteU64(records, publish_time_ns);
  records.append(data);
}

std::string FrameRecord(uint8_t opcode, const std::string& payload) {
  std::string framed;
  WriteU8(framed, opcode);
  WriteU64(framed, payload.size());
  framed.append(payload);
  return framed;
}

uint64_t CheckedMessageTimeNs(int64_t value) {
  if (value < 0) {
    throw InvalidInputException(
        "mcap: message timestamp %lld is negative, and a container only carries nanoseconds from "
        "1970 on",
        value);
  }
  return static_cast<uint64_t>(value);
}

std::string SchemaKey(const SchemaFields& schema) {
  std::string identity = schema.name;
  identity.push_back('\x1f');
  identity.append(schema.encoding);
  identity.push_back('\x1f');
  identity.append(schema.data);
  return identity;
}

std::string SchemaId(const hyleon::sql::McapMessage& message) {
  return SchemaKey({.name = message.schema_name,
                    .encoding = message.schema_encoding,
                    .data = message.schema_data});
}

std::string ChannelKey(const ChannelFields& channel) {
  std::string key = channel.topic;
  key.push_back('\x1f');
  key.append(channel.message_encoding);
  key.push_back('\x1f');
  key.append(channel.schema_key);
  for (const auto& entry : channel.metadata) {
    key.push_back('\x1f');
    key.append(entry.first);
    key.push_back('\x1e');
    key.append(entry.second);
  }
  return key;
}

std::string ChannelId(const hyleon::sql::McapMessage& message) {
  return ChannelKey({.topic = message.topic,
                     .message_encoding = message.message_encoding,
                     .schema_key = SchemaId(message),
                     .metadata = message.channel_metadata});
}

std::string SchemaPayload(uint16_t id, const SchemaFields& schema) {
  std::string payload;
  WriteLittleEndian(payload, id, 2);
  WriteLenPrefixedBytes(payload, schema.name, "schema name");
  WriteLenPrefixedBytes(payload, schema.encoding, "schema encoding");
  WriteLenPrefixedBytes(payload, schema.data, "schema data");
  return payload;
}

std::string SchemaPayload(uint16_t id, const hyleon::sql::McapMessage& message) {
  return SchemaPayload(id, {.name = message.schema_name,
                            .encoding = message.schema_encoding,
                            .data = message.schema_data});
}

std::string ChannelPayload(uint16_t id, uint16_t schema_id, const std::string& topic,
                           const std::string& message_encoding,
                           const std::map<std::string, std::string>& metadata_entries) {
  std::string payload;
  WriteLittleEndian(payload, id, 2);
  WriteLittleEndian(payload, schema_id, 2);
  WriteLenPrefixedBytes(payload, topic, "channel topic");
  WriteLenPrefixedBytes(payload, message_encoding, "channel message encoding");
  std::string metadata;
  for (const auto& entry : metadata_entries) {
    WriteLenPrefixedBytes(metadata, entry.first, "channel metadata key");
    WriteLenPrefixedBytes(metadata, entry.second, "channel metadata value");
  }
  WriteLenPrefixedBytes(payload, metadata, "channel metadata");
  return payload;
}

std::string ChannelPayload(uint16_t id, uint16_t schema_id,
                           const hyleon::sql::McapMessage& message) {
  return ChannelPayload(id, schema_id, message.topic, message.message_encoding,
                        message.channel_metadata);
}

std::string MessagePayload(const MessageFields& message) {
  std::string payload;
  WriteLittleEndian(payload, message.channel_id, 2);
  WriteU32(payload, message.sequence);
  WriteU64(payload, message.log_time_ns);
  WriteU64(payload, message.publish_time_ns);
  payload.append(message.data);
  return payload;
}

std::string HeaderPayload(const std::string& profile, const std::string& library) {
  std::string payload;
  WriteLenPrefixedBytes(payload, profile, "header profile");
  WriteLenPrefixedBytes(payload, library, "header library");
  return payload;
}

std::string StatisticsPayload(const std::map<uint16_t, uint64_t>& channel_counts,
                              const StatisticsTimes& times, const StatisticsSummary& summary) {
  uint64_t message_count = 0;
  for (const auto& channel : channel_counts) {
    message_count += channel.second;
  }
  std::string payload;
  WriteU64(payload, message_count);
  WriteLittleEndian(payload, summary.schema_count, 2);
  WriteU32(payload, summary.channel_count);
  WriteU32(payload, summary.attachment_count);
  WriteU32(payload, summary.metadata_count);
  WriteU32(payload, summary.chunk_count);
  WriteU64(payload, times.start_ns);
  WriteU64(payload, times.end_ns);
  std::string counts;
  for (const auto& channel : channel_counts) {
    WriteLittleEndian(counts, channel.first, 2);
    WriteU64(counts, channel.second);
  }
  WriteLenPrefixedBytes(payload, counts, "mcap statistics channel counts");
  return payload;
}

std::string FooterPayload(uint64_t summary_start, uint64_t summary_offset_start) {
  std::string payload;
  WriteU64(payload, summary_start);
  WriteU64(payload, summary_offset_start);
  WriteU32(payload, 0);
  return payload;
}

std::string DataEndPayload(uint32_t data_section_crc) {
  std::string payload;
  WriteU32(payload, data_section_crc);
  return payload;
}

std::string AttachmentIndexPayload(uint64_t offset, uint64_t length, const std::string& record) {
  McapPayloadReader reader(record);
  const auto log_time_ns = reader.U64();
  const auto publish_time_ns = reader.U64();
  const auto name = reader.String();
  const auto media_type = reader.String();
  const auto data_bytes = reader.U64();
  std::string payload;
  WriteU64(payload, offset);
  WriteU64(payload, length);
  WriteU64(payload, log_time_ns);
  WriteU64(payload, publish_time_ns);
  WriteU64(payload, data_bytes);
  WriteLenPrefixedBytes(payload, name, "attachment name");
  WriteLenPrefixedBytes(payload, media_type, "attachment media type");
  return payload;
}

std::string MetadataIndexPayload(uint64_t offset, uint64_t length, const std::string& record) {
  McapPayloadReader reader(record);
  const auto name = reader.String();
  std::string payload;
  WriteU64(payload, offset);
  WriteU64(payload, length);
  WriteLenPrefixedBytes(payload, name, "metadata name");
  return payload;
}

duckdb::unique_ptr<duckdb::FileHandle> OpenForWrite(duckdb::FileSystem& fs,
                                                    const std::string& path) {
  duckdb::unique_ptr<duckdb::FileHandle> file;
  HyleonRunOrTranslateFailure("cannot write " + path,
                              [&] { file = hyleon::storage::OpenExclusiveFile(fs, path); });
  return file;
}
constexpr duckdb::idx_t kCopyBytes = 64ULL * 1024ULL;

void TransferBytes(duckdb::FileHandle& file, duckdb::idx_t size, duckdb::FileHandle* target,
                   uint32_t* crc) {
  std::array<char, kCopyBytes> buffer{};
  while (size > 0) {
    const auto block = std::min<duckdb::idx_t>(size, kCopyBytes);
    ReadBlock(file, buffer.data(), block, "the mcap container");
    if (target != nullptr) {
      WriteAll(*target, std::string_view(buffer.data(), static_cast<size_t>(block)),
               "the mcap container");
    }
    if (crc != nullptr) {
      *crc = Crc32Update(*crc, std::string_view(buffer.data(), static_cast<size_t>(block)));
    }
    size -= block;
  }
}

std::string ReadPayload(duckdb::FileHandle& file, duckdb::idx_t size, duckdb::FileHandle* target) {
  std::string payload(static_cast<size_t>(size), '\0');
  if (size > 0) {
    ReadBlock(file, payload.data(), size, "the mcap container");
  }
  if (target != nullptr) {
    WriteAll(*target, std::string_view(payload.data(), static_cast<size_t>(size)),
             "the mcap container");
  }
  return payload;
}

void CheckMcapMagic(duckdb::FileHandle& source, size_t size, const std::string& path) {
  if (size < kMcapMagic.size() * 2) {
    throw InvalidInputException("the file at %s is not an MCAP container", path);
  }
  std::string magic(kMcapMagic.size(), '\0');
  ReadBlock(source, magic.data(), static_cast<duckdb::idx_t>(kMcapMagic.size()),
            "the mcap container");
  if (!HasPrefix(magic, std::string_view(kMcapMagic.data(), kMcapMagic.size()))) {
    throw InvalidInputException("the file at %s is not an MCAP container", path);
  }
}

std::string WriteMcap(const std::vector<hyleon::sql::McapMessage>& messages,
                      const std::string& profile, const std::string& library) {
  MakeU32(profile.size(), "header profile");
  MakeU32(library.size(), "header library");
  for (const auto& message : messages) {
    RequireSchemaLengths(message.schema_name, message.schema_encoding, message.schema_data);
    RequireChannelLengths(message.topic, message.message_encoding, message.channel_metadata);
  }
  std::string out;
  out.append(kMcapMagic.data(), kMcapMagic.size());
  out.append(FrameRecord(kMcapOpHeader, HeaderPayload(profile, library)));

  std::map<std::string, uint16_t> schema_ids;
  std::map<std::string, uint16_t> channel_ids;
  std::vector<std::string> schema_payloads;
  std::vector<std::string> channel_payloads;
  std::map<uint16_t, uint64_t> channel_counts;
  uint64_t start_time = 0;
  uint64_t end_time = 0;
  uint32_t next_sequence = 0;
  for (const auto& message : messages) {
    const auto sequence = message.sequence_set ? message.sequence : McapSequence(next_sequence);
    const auto log_time = CheckedMessageTimeNs(message.log_time_ns);
    const auto publish_time = CheckedMessageTimeNs(
        message.publish_time_ns == 0 ? message.log_time_ns : message.publish_time_ns);
    const auto schema_key = SchemaId(message);
    if (schema_ids.find(schema_key) == schema_ids.end()) {
      const auto id = hyleon::sql::McapRecordId(schema_ids.size() + 1, "schema");
      schema_ids.emplace(schema_key, id);
      schema_payloads.push_back(SchemaPayload(id, message));
      out.append(FrameRecord(kMcapOpSchema, schema_payloads.back()));
    }
    const auto channel_key = ChannelId(message);
    if (channel_ids.find(channel_key) == channel_ids.end()) {
      const auto id = hyleon::sql::McapRecordId(channel_ids.size() + 1, "channel");
      channel_ids.emplace(channel_key, id);
      channel_payloads.push_back(ChannelPayload(id, schema_ids.at(schema_key), message));
      out.append(FrameRecord(kMcapOpChannel, channel_payloads.back()));
    }
    out.append(FrameRecord(
        kMcapOpMessage,
        MessagePayload({.channel_id = channel_ids.at(channel_key),
                        .sequence = sequence,
                        .log_time_ns = log_time,
                        .publish_time_ns = publish_time,
                        .data = message.payload_view.empty() ? std::string_view(message.data)
                                                             : message.payload_view})));
    if (next_sequence == 0) {
      start_time = log_time;
      end_time = log_time;
    }
    start_time = std::min(start_time, log_time);
    end_time = std::max(end_time, log_time);
    channel_counts[channel_ids.at(channel_key)]++;
    next_sequence = McapSequence(static_cast<uint64_t>(sequence) + 1);
  }
  out.append(FrameRecord(kMcapOpDataEnd, DataEndPayload(Crc32Final(Crc32Update(kCrC32Init, out)))));
  const auto summary_start = out.size();
  for (const auto& payload : schema_payloads) {
    out.append(FrameRecord(kMcapOpSchema, payload));
  }
  for (const auto& payload : channel_payloads) {
    out.append(FrameRecord(kMcapOpChannel, payload));
  }
  StatisticsSummary summary;
  summary.schema_count = MakeU16(schema_ids.size(), "mcap statistics schema count");
  summary.channel_count = MakeU32(channel_ids.size(), "mcap statistics channel count");
  out.append(FrameRecord(
      kMcapOpStatistics,
      StatisticsPayload(channel_counts, StatisticsTimes{start_time, end_time}, summary)));
  out.append(FrameRecord(kMcapOpFooter, FooterPayload(summary_start, 0)));
  out.append(kMcapMagic.data(), kMcapMagic.size());
  return out;
}

}
