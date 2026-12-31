#include "mcap_writer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "exception_classify.hpp"
#include "io_transfer.hpp"
#include "little_endian.hpp"
#include "mcap_format.hpp"
#include "mcap_payload_reader.hpp"
#include "test/mcap_writer_test_support.hpp"

namespace duckdb::physical_ai {

namespace {

constexpr size_t kChunkBytes = 4ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMessageHeaderBytes = 22;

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

struct SchemaFields {
  std::string name;
  std::string encoding;
  std::string data;
};

std::string SchemaKey(const SchemaFields& schema) {
  std::string identity = schema.name;
  identity.push_back('\x1f');
  identity.append(schema.encoding);
  identity.push_back('\x1f');
  identity.append(schema.data);
  return identity;
}

std::string SchemaId(const McapMessage& message) {
  return SchemaKey({.name = message.schema_name,
                    .encoding = message.schema_encoding,
                    .data = message.schema_data});
}

struct ChannelFields {
  std::string topic;
  std::string message_encoding;
  std::string schema_key;
  std::map<std::string, std::string> metadata;
};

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

std::string ChannelId(const McapMessage& message) {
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

std::string SchemaPayload(uint16_t id, const McapMessage& message) {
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

std::string ChannelPayload(uint16_t id, uint16_t schema_id, const McapMessage& message) {
  return ChannelPayload(id, schema_id, message.topic, message.message_encoding,
                        message.channel_metadata);
}

struct MessageFields {
  uint16_t channel_id = 0;
  uint32_t sequence = 0;
  uint64_t log_time_ns = 0;
  uint64_t publish_time_ns = 0;
  std::string_view data;
};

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

void WriteMagic(FileHandle& file) {
  WriteAll(file, std::string_view(kMcapMagic.data(), kMcapMagic.size()), "the mcap container");
}

unique_ptr<FileHandle> OpenForWrite(FileSystem& fs, const std::string& path) {
  unique_ptr<FileHandle> file;
  HyleonRunOrTranslateFailure("cannot write " + path,
                              [&] { file = physical_ai::OpenExclusiveFile(fs, path); });
  return file;
}
constexpr idx_t kCopyBytes = 64ULL * 1024ULL;

void TransferBytes(FileHandle& file, idx_t size, FileHandle* target, uint32_t* crc) {
  std::array<char, kCopyBytes> buffer{};
  while (size > 0) {
    const auto block = std::min<idx_t>(size, kCopyBytes);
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

std::string ReadPayload(FileHandle& file, idx_t size, FileHandle* target) {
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

void CheckMcapMagic(FileHandle& source, size_t size, const std::string& path) {
  if (size < kMcapMagic.size() * 2) {
    throw InvalidInputException("the file at %s is not an MCAP container", path);
  }
  std::string magic(kMcapMagic.size(), '\0');
  ReadBlock(source, magic.data(), static_cast<idx_t>(kMcapMagic.size()), "the mcap container");
  if (!HasPrefix(magic, std::string_view(kMcapMagic.data(), kMcapMagic.size()))) {
    throw InvalidInputException("the file at %s is not an MCAP container", path);
  }
}

}

uint16_t McapRecordId(uint64_t ordinal, const char* field) {
  if (ordinal == 0 || ordinal > std::numeric_limits<uint16_t>::max()) {
    throw InvalidInputException("mcap: %s ids stop at %u, and this container needs id %llu", field,
                                static_cast<unsigned int>(std::numeric_limits<uint16_t>::max()),
                                ordinal);
  }
  return static_cast<uint16_t>(ordinal);
}

uint32_t McapSequence(uint64_t ordinal) {
  return MakeU32(ordinal, "mcap message sequence field");
}

void McapStreamWriter::WriteRecord(uint8_t opcode, const std::string& payload) {
  auto framed = FrameRecord(opcode, payload);
  WriteAll(*file_, framed, "the mcap container");
  offset_ += framed.size();
  data_crc_ = Crc32Update(data_crc_, framed);
}

void McapStreamWriter::Open(FileSystem& fs, const std::string& path, const McapHeaderFields& header,
                            bool append) {
  data_crc_ = CRC32_INIT;
  MakeU32(header.profile.size(), "header profile");
  MakeU32(header.library.size(), "header library");
  if (append) {
    OpenForAppend(fs, path);
    return;
  }

  if (fs.FileExists(path)) {
    throw IOException("cannot write %s: the file already exists", path);
  }
  path_ = path;
  staged_path_ = path + ".tmp";
  file_ = OpenForWrite(fs, staged_path_);
  WriteMagic(*file_);
  data_crc_ = Crc32Update(data_crc_, std::string_view(kMcapMagic.data(), kMcapMagic.size()));
  offset_ = kMcapMagic.size();
  WriteRecord(kMcapOpHeader, HeaderPayload(header.profile, header.library));
}

McapStreamWriter::~McapStreamWriter() {
  if (finished_ || !file_) {
    return;
  }
  auto& fs = file_->file_system;
  file_->Close();
  if (!staged_path_.empty()) {
    fs.TryRemoveFile(staged_path_);
  }
}

void McapStreamWriter::OpenForAppend(FileSystem& fs, const std::string& path) {
  const auto source = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
  const auto size = static_cast<size_t>(source->GetFileSize());
  CheckMcapMagic(*source, size, path);

  path_ = path;
  staged_path_ = path + ".tmp";

  std::set<uint16_t> summarised_schemas;
  std::set<uint16_t> summarised_channels;
  size_t offset = kMcapMagic.size();
  size_t keep = offset;
  bool in_summary = false;
  StageIntoFile(fs, path, {}, [&](FileHandle& staged) {
    StageBytes(staged, kMcapMagic.data(), static_cast<idx_t>(kMcapMagic.size()));
    while (offset + kMcapRecordPrefixBytes <= size) {
      std::string header(kMcapRecordPrefixBytes, '\0');
      ReadBlock(*source, header.data(), kMcapRecordPrefixBytes, path);
      McapRecordPrefix prefix;
      if (!TryReadMcapRecordPrefix(header, 0, prefix)) {
        break;
      }
      const auto opcode = prefix.opcode;
      const auto length = prefix.length;
      if (length > size - offset - kMcapRecordPrefixBytes) {
        break;
      }
      const auto payload_size = static_cast<idx_t>(length);
      if (opcode == kMcapOpDataEnd) {
        in_summary = true;
        TransferBytes(*source, payload_size, nullptr, nullptr);
      } else if (opcode == kMcapOpSchema) {
        const auto payload = ReadPayload(*source, payload_size, nullptr);
        if (!in_summary) {
          StageBytes(staged, header.data(), kMcapRecordPrefixBytes);
          StageBytes(staged, payload.data(), payload_size);
        }
        ReplaySchema(payload, in_summary, summarised_schemas);
      } else if (opcode == kMcapOpChannel) {
        const auto payload = ReadPayload(*source, payload_size, nullptr);
        if (!in_summary) {
          StageBytes(staged, header.data(), kMcapRecordPrefixBytes);
          StageBytes(staged, payload.data(), payload_size);
        }
        ReplayChannel(payload, in_summary, summarised_channels);
      } else if (opcode == kMcapOpAttachment) {
        const auto payload = ReadPayload(*source, payload_size, nullptr);
        if (!in_summary) {
          ReplayAttachment(payload, static_cast<uint64_t>(keep));
          StageBytes(staged, header.data(), kMcapRecordPrefixBytes);
          StageBytes(staged, payload.data(), payload_size);
        }
      } else if (opcode == kMcapOpMetadata) {
        const auto payload = ReadPayload(*source, payload_size, nullptr);
        if (!in_summary) {
          ReplayMetadata(payload, static_cast<uint64_t>(keep));
          StageBytes(staged, header.data(), kMcapRecordPrefixBytes);
          StageBytes(staged, payload.data(), payload_size);
        }
      } else if (opcode == kMcapOpChunkIndex && in_summary) {
        ReplayChunkIndex(ReadPayload(*source, payload_size, nullptr));
      } else if (opcode == kMcapOpStatistics && in_summary) {
        ReplayStatistics(ReadPayload(*source, payload_size, nullptr));
      } else {
        if (!in_summary) {
          StageBytes(staged, header.data(), kMcapRecordPrefixBytes);
        }
        TransferBytes(*source, payload_size, in_summary ? nullptr : &staged,
                      in_summary ? nullptr : &data_crc_);
      }
      offset += kMcapRecordPrefixBytes + static_cast<size_t>(length);
      if (!in_summary) {
        keep = offset;
      }
    }
  });
  source->Close();

  staged_path_.clear();

  sequence_ = McapSequence(message_count_);
  message_written_ = message_count_ > 0;

  file_ = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE);
  file_->Seek(static_cast<idx_t>(keep));
  offset_ = keep;
}

void McapStreamWriter::StageBytes(FileHandle& staged, const char* data, idx_t size) {
  WriteAll(staged, std::string_view(data, static_cast<size_t>(size)), "the mcap container");
  data_crc_ = Crc32Update(data_crc_, std::string_view(data, static_cast<size_t>(size)));
}

void McapStreamWriter::ReplaySchema(const std::string& payload, bool in_summary,
                                    std::set<uint16_t>& summarised_schemas) {
  McapPayloadReader reader(payload);
  const auto id = reader.U16();
  if (!in_summary && summarised_schemas.insert(id).second) {
    schema_payloads_.push_back(payload);
  }
  const auto name = reader.String();
  const auto encoding = reader.String();
  const auto data = reader.String();
  const auto identity = SchemaKey(
      {.name = std::string(name), .encoding = std::string(encoding), .data = std::string(data)});
  schema_ids_[identity] = id;
  schema_keys_[id] = identity;
}

void McapStreamWriter::ReplayChannel(const std::string& payload, bool in_summary,
                                     std::set<uint16_t>& summarised_channels) {
  McapPayloadReader reader(payload);
  const auto id = reader.U16();
  if (!in_summary && summarised_channels.insert(id).second) {
    channel_payloads_.push_back(payload);
  }
  const auto schema_id = reader.U16();
  const auto topic = std::string(reader.String());
  const auto encoding = std::string(reader.String());
  std::map<std::string, std::string> metadata;
  for (auto& entry : ReadMcapStringMap(reader)) {
    metadata.emplace(std::move(entry.first), std::move(entry.second));
  }
  channel_keys_[id] = std::string();
  const auto found = schema_keys_.find(schema_id);
  if (found != schema_keys_.end()) {
    const auto key = ChannelKey({.topic = topic,
                                 .message_encoding = encoding,
                                 .schema_key = found->second,
                                 .metadata = metadata});
    channel_ids_[key] = id;
    channel_keys_[id] = key;
  }
}

void McapStreamWriter::ReplayAttachment(const std::string& payload, uint64_t record_offset) {
  attachment_index_payloads_.push_back(AttachmentIndexPayload(
      record_offset,
      static_cast<uint64_t>(kMcapRecordPrefixBytes) + static_cast<uint64_t>(payload.size()),
      payload));
}

void McapStreamWriter::ReplayMetadata(const std::string& payload, uint64_t record_offset) {
  metadata_index_payloads_.push_back(MetadataIndexPayload(
      record_offset,
      static_cast<uint64_t>(kMcapRecordPrefixBytes) + static_cast<uint64_t>(payload.size()),
      payload));
}

void McapStreamWriter::ReplayChunkIndex(const std::string& payload) {
  McapPayloadReader reader(payload);
  ChunkIndexInfo info;
  info.start_time_ns = reader.U64();
  info.end_time_ns = reader.U64();
  info.chunk_start_offset = reader.U64();
  info.chunk_length = reader.U64();
  for (const auto& entry : ReadMcapChannelU64Map(reader)) {
    info.message_index_offsets[entry.first] = entry.second;
  }
  info.message_index_length = reader.U64();
  reader.Take(reader.U32());
  info.compressed_size = reader.U64();
  info.uncompressed_size = reader.U64();
  chunk_indexes_.push_back(std::move(info));
}

void McapStreamWriter::ReplayStatistics(const std::string& payload) {
  McapPayloadReader reader(payload);
  message_count_ = reader.U64();
  reader.U16();
  reader.U32();
  reader.U32();
  reader.U32();
  reader.U32();
  start_time_ns_ = reader.U64();
  end_time_ns_ = reader.U64();
  for (const auto& entry : ReadMcapChannelU64Map(reader)) {
    channel_counts_[entry.first] = entry.second;
  }
}

void McapStreamWriter::Write(const McapMessage& message) {
  RequireSchemaLengths(message.schema_name, message.schema_encoding, message.schema_data);
  RequireChannelLengths(message.topic, message.message_encoding, message.channel_metadata);
  const auto log_time = CheckedMessageTimeNs(message.log_time_ns);
  const auto publish_time = CheckedMessageTimeNs(
      message.publish_time_ns == 0 ? message.log_time_ns : message.publish_time_ns);
  const bool identity_changed = !last_identity_valid_ || message.topic != last_identity_.topic ||
                                message.schema_name != last_identity_.schema_name ||
                                message.schema_encoding != last_identity_.schema_encoding ||
                                message.schema_data != last_identity_.schema_data ||
                                message.message_encoding != last_identity_.message_encoding ||
                                message.channel_metadata != last_identity_.channel_metadata;
  if (identity_changed) {
    last_schema_key_ = SchemaId(message);
    last_channel_key_ = ChannelId(message);
    last_identity_ = message;
    last_identity_valid_ = true;
  }
  const auto& schema_key = last_schema_key_;
  if (schema_ids_.find(schema_key) == schema_ids_.end()) {
    const auto id = NextSchemaId();
    schema_ids_.emplace(schema_key, id);
    schema_keys_.emplace(id, schema_key);
    schema_payloads_.push_back(SchemaPayload(id, message));
    WriteRecord(kMcapOpSchema, schema_payloads_.back());
  }
  const auto schema_id = schema_ids_.at(schema_key);

  const auto& channel_key = last_channel_key_;
  if (channel_ids_.find(channel_key) == channel_ids_.end()) {
    const auto id = NextChannelId();
    channel_ids_.emplace(channel_key, id);
    channel_keys_.emplace(id, channel_key);
    channel_payloads_.push_back(ChannelPayload(id, schema_id, message));
    WriteRecord(kMcapOpChannel, channel_payloads_.back());
  }
  const auto channel_id = channel_ids_.at(channel_key);

  if (!chunk_open_) {
    chunk_records_.clear();
    chunk_records_.reserve(kChunkBytes + kMcapRecordPrefixBytes + kMessageHeaderBytes + 4096);
  }
  chunk_entries_.emplace_back(
      channel_id, std::make_pair(log_time, static_cast<uint64_t>(ChunkRecords().size()) +
                                               static_cast<uint64_t>(kMcapRecordPrefixBytes)));
  AppendMessageRecord(
      ChunkRecords(), channel_id, message.sequence_set ? message.sequence : McapSequence(sequence_),
      log_time, publish_time,
      message.payload_view.empty() ? std::string_view(message.data) : message.payload_view);
  if (!chunk_open_) {
    chunk_start_time_ns_ = log_time;
    chunk_end_time_ns_ = log_time;
    chunk_open_ = true;
  }
  chunk_start_time_ns_ = std::min(chunk_start_time_ns_, log_time);
  chunk_end_time_ns_ = std::max(chunk_end_time_ns_, log_time);
  if (!message_written_) {
    start_time_ns_ = log_time;
    end_time_ns_ = log_time;
  }
  start_time_ns_ = std::min(start_time_ns_, log_time);
  end_time_ns_ = std::max(end_time_ns_, log_time);
  channel_counts_[channel_id]++;
  message_count_++;
  message_written_ = true;
  sequence_ = sequence_ + 1;
  if (ChunkRecords().size() >= kChunkBytes) {
    FlushChunk();
  }
}

uint16_t McapStreamWriter::NextSchemaId() const {
  uint32_t id = 1;
  while (id <= std::numeric_limits<uint16_t>::max() &&
         schema_keys_.find(static_cast<uint16_t>(id)) != schema_keys_.end()) {
    id++;
  }
  return McapRecordId(id, "schema");
}

uint16_t McapStreamWriter::NextChannelId() const {
  uint32_t id = 1;
  while (id <= std::numeric_limits<uint16_t>::max() &&
         channel_keys_.find(static_cast<uint16_t>(id)) != channel_keys_.end()) {
    id++;
  }
  return McapRecordId(id, "channel");
}

void McapStreamWriter::DeclareSchema(uint16_t schema_id, const std::string& name,
                                     const std::string& encoding, const std::string& data) {
  if (schema_id == 0) {
    throw InvalidInputException("schema id 0 is reserved for a message that carries no schema");
  }
  RequireSchemaLengths(name, encoding, data);
  const auto key = SchemaKey({.name = name, .encoding = encoding, .data = data});
  const auto declared = schema_ids_.find(key);
  if (declared != schema_ids_.end()) {
    if (declared->second != schema_id) {
      throw InvalidInputException("schema %s is already declared as id %u, not %u", name,
                                  declared->second, schema_id);
    }
    return;
  }
  if (schema_keys_.find(schema_id) != schema_keys_.end()) {
    throw InvalidInputException("schema id %u already names another schema", schema_id);
  }
  schema_ids_.emplace(key, schema_id);
  schema_keys_.emplace(schema_id, key);
  schema_payloads_.push_back(
      SchemaPayload(schema_id, {.name = name, .encoding = encoding, .data = data}));
  WriteRecord(kMcapOpSchema, schema_payloads_.back());
}

void McapStreamWriter::DeclareChannel(uint16_t channel_id, const std::string& topic,
                                      uint16_t schema_id, const std::string& message_encoding,
                                      const std::map<std::string, std::string>& metadata) {
  if (channel_id == 0) {
    throw InvalidInputException("channel id 0 is reserved");
  }
  RequireChannelLengths(topic, message_encoding, metadata);
  const auto schema = schema_keys_.find(schema_id);
  if (schema == schema_keys_.end()) {
    throw InvalidInputException("channel %s needs schema id %u, and no such schema is declared",
                                topic, schema_id);
  }
  const auto key = ChannelKey({.topic = topic,
                               .message_encoding = message_encoding,
                               .schema_key = schema->second,
                               .metadata = metadata});
  const auto declared = channel_ids_.find(key);
  if (declared != channel_ids_.end()) {
    if (declared->second != channel_id) {
      throw InvalidInputException("channel %s is already declared as id %u, not %u", topic,
                                  declared->second, channel_id);
    }
    return;
  }
  if (channel_keys_.find(channel_id) != channel_keys_.end()) {
    throw InvalidInputException("channel id %u already names another channel", channel_id);
  }
  channel_ids_.emplace(key, channel_id);
  channel_keys_.emplace(channel_id, key);
  channel_payloads_.push_back(
      ChannelPayload(channel_id, schema_id, topic, message_encoding, metadata));
  WriteRecord(kMcapOpChannel, channel_payloads_.back());
}

std::string& McapStreamWriter::ChunkRecords() {
  return chunk_records_;
}

void McapStreamWriter::FlushChunk() {
  if (!chunk_open_) {
    return;
  }
  std::string envelope;
  WriteU64(envelope, chunk_start_time_ns_);
  WriteU64(envelope, chunk_end_time_ns_);
  WriteU64(envelope, static_cast<uint64_t>(chunk_records_.size()));
  WriteU32(envelope, 0);
  WriteLenPrefixedBytes(envelope, std::string_view(), "chunk compression");
  WriteU64(envelope, static_cast<uint64_t>(chunk_records_.size()));

  ChunkIndexInfo info;
  info.start_time_ns = chunk_start_time_ns_;
  info.end_time_ns = chunk_end_time_ns_;
  info.chunk_start_offset = offset_;
  const auto chunk_payload =
      static_cast<uint64_t>(envelope.size()) + static_cast<uint64_t>(chunk_records_.size());
  info.chunk_length = kMcapRecordPrefixBytes + chunk_payload;
  info.uncompressed_size = static_cast<uint64_t>(chunk_records_.size());
  info.compressed_size = info.uncompressed_size;

  std::string frame;
  WriteU8(frame, kMcapOpChunk);
  WriteU64(frame, chunk_payload);
  WriteAll(*file_, frame, "the mcap container");
  offset_ += frame.size();
  data_crc_ = Crc32Update(data_crc_, frame);
  WriteAll(*file_, envelope, "the mcap container");
  offset_ += envelope.size();
  data_crc_ = Crc32Update(data_crc_, envelope);
  WriteAll(*file_, chunk_records_, "the mcap container");
  offset_ += chunk_records_.size();
  data_crc_ = Crc32Update(data_crc_, chunk_records_);

  std::map<uint16_t, std::string> per_channel;
  for (const auto& entry : chunk_entries_) {
    auto& index = per_channel[entry.first];
    WriteU64(index, entry.second.first);
    WriteU64(index, entry.second.second);
  }
  uint64_t index_length = 0;
  for (auto& channel : per_channel) {
    std::string index_payload;
    WriteLittleEndian(index_payload, channel.first, 2);
    WriteLenPrefixedBytes(index_payload, channel.second, "mcap message index bytes");
    info.message_index_offsets[channel.first] = offset_;
    WriteRecord(kMcapOpMessageIndex, index_payload);
    index_length += kMcapRecordPrefixBytes + static_cast<uint64_t>(index_payload.size());
  }
  info.message_index_length = index_length;
  chunk_indexes_.push_back(std::move(info));
  chunk_records_.clear();
  chunk_entries_.clear();
  chunk_open_ = false;
}

void McapStreamWriter::WriteSummary() {
  for (const auto& payload : schema_payloads_) {
    WriteRecord(kMcapOpSchema, payload);
  }
  for (const auto& payload : channel_payloads_) {
    WriteRecord(kMcapOpChannel, payload);
  }
  for (const auto& info : chunk_indexes_) {
    std::string payload;
    WriteU64(payload, info.start_time_ns);
    WriteU64(payload, info.end_time_ns);
    WriteU64(payload, info.chunk_start_offset);
    WriteU64(payload, info.chunk_length);
    std::string offsets;
    for (const auto& entry : info.message_index_offsets) {
      WriteLittleEndian(offsets, entry.first, 2);
      WriteU64(offsets, entry.second);
    }
    WriteLenPrefixedBytes(payload, offsets, "mcap chunk index offsets");
    WriteU64(payload, info.message_index_length);
    WriteLenPrefixedBytes(payload, std::string_view(), "chunk compression");
    WriteU64(payload, info.compressed_size);
    WriteU64(payload, info.uncompressed_size);
    WriteRecord(kMcapOpChunkIndex, payload);
  }
  for (const auto& payload : attachment_index_payloads_) {
    WriteRecord(kMcapOpAttachmentIndex, payload);
  }
  for (const auto& payload : metadata_index_payloads_) {
    WriteRecord(kMcapOpMetadataIndex, payload);
  }
  StatisticsTimes times;
  times.start_ns = start_time_ns_;
  times.end_ns = end_time_ns_;
  StatisticsSummary summary;
  for (const auto& schema : schema_keys_) {
    if (schema.first != 0) {
      summary.schema_count++;
    }
  }
  summary.channel_count = MakeU32(channel_keys_.size(), "mcap statistics channel count");
  summary.attachment_count =
      MakeU32(attachment_index_payloads_.size(), "mcap statistics attachment count");
  summary.metadata_count =
      MakeU32(metadata_index_payloads_.size(), "mcap statistics metadata count");
  summary.chunk_count = MakeU32(chunk_indexes_.size(), "mcap statistics chunk count");
  WriteRecord(kMcapOpStatistics, StatisticsPayload(channel_counts_, times, summary));
}

void McapStreamWriter::Finish() {
  FlushChunk();
  WriteRecord(kMcapOpDataEnd, DataEndPayload(Crc32Final(data_crc_)));
  const auto summary_start = offset_;
  WriteSummary();
  WriteRecord(kMcapOpFooter, FooterPayload(summary_start, 0));
  WriteMagic(*file_);
  auto& fs = file_->file_system;
  file_->Close();
  if (!staged_path_.empty()) {
    fs.MoveFile(staged_path_, path_);
  }
  finished_ = true;
}

std::string WriteMcap(const std::vector<McapMessage>& messages, const std::string& profile,
                      const std::string& library) {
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
      const auto id = McapRecordId(schema_ids.size() + 1, "schema");
      schema_ids.emplace(schema_key, id);
      schema_payloads.push_back(SchemaPayload(id, message));
      out.append(FrameRecord(kMcapOpSchema, schema_payloads.back()));
    }
    const auto channel_key = ChannelId(message);
    if (channel_ids.find(channel_key) == channel_ids.end()) {
      const auto id = McapRecordId(channel_ids.size() + 1, "channel");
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
  out.append(FrameRecord(kMcapOpDataEnd, DataEndPayload(Crc32Final(Crc32Update(CRC32_INIT, out)))));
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

namespace hyleon_testing {

unique_ptr<FileHandle> McapOpenForWriteSeam(FileSystem& fs, const std::string& path) {
  return OpenForWrite(fs, path);
}

}
}
