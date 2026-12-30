#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"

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

#include "detail/mcap_writer_records.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_format.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_payload_reader.hpp"
#include "duckdb/hyleon/storage/io_transfer.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

using namespace duckdb::hyleon::storage;
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::mcap {

using namespace detail;

namespace {

constexpr size_t kChunkBytes = 4ULL * 1024ULL * 1024ULL;

void WriteMagic(FileHandle& file) {
  WriteAll(file, std::string_view(kMcapMagic.data(), kMcapMagic.size()), "the mcap container");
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
  data_crc_ = kCrC32Init;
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
      record_offset, static_cast<uint64_t>(kMcapRecordPrefixBytes + payload.size()), payload));
}

void McapStreamWriter::ReplayMetadata(const std::string& payload, uint64_t record_offset) {
  metadata_index_payloads_.push_back(MetadataIndexPayload(
      record_offset, static_cast<uint64_t>(kMcapRecordPrefixBytes + payload.size()), payload));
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

}

namespace hyleon::testing {

duckdb::unique_ptr<duckdb::FileHandle> McapOpenForWriteSeam(duckdb::FileSystem& fs,
                                                            const std::string& path) {
  return duckdb::hyleon::functions::mcap::detail::OpenForWrite(fs, path);
}

}
