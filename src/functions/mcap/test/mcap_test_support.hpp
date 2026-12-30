#pragma once

#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_codec.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_format.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::testing;

namespace hyleon::testing {

using duckdb::hyleon::functions::mcap::kMcapFooterAndMagicBytes;
using duckdb::hyleon::functions::mcap::kMcapMagic;
using duckdb::hyleon::functions::mcap::kMcapRecordPrefixBytes;
using duckdb::hyleon::functions::mcap::McapRecordPrefix;
using duckdb::hyleon::functions::mcap::TryReadMcapRecordPrefix;

inline void RemoveFile(const char* path) {
  if (std::remove(path) != 0 && errno != ENOENT) {
    throw std::runtime_error(std::string("could not remove ") + path);
  }
}

class EngineFileSystemFixture {
public:
  EngineFileSystemFixture() : engine(nullptr) {
    session = std::make_unique<duckdb::Connection>(engine);
  }

  duckdb::FileSystem& FileSystem() {
    return duckdb::FileSystem::GetFileSystem(*session->context);
  }

private:
  duckdb::DuckDB engine;
  std::unique_ptr<duckdb::Connection> session;
};

inline void AppendTo(duckdb::FileSystem& fs, const std::string& path) {
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "", .library = "hyleon"}, true);
}

inline void RequireAppendOutcome(duckdb::FileSystem& fs, const std::string& path, bool refused,
                                 const std::string& kept) {
  if (refused) {
    REQUIRE_THROWS_AS(AppendTo(fs, path), duckdb::InvalidInputException);
  } else {
    REQUIRE_NOTHROW(AppendTo(fs, path));
  }
  REQUIRE((ReadFile(path) == kept));
  REQUIRE(!std::ifstream(path + ".tmp").good());
}

inline std::string_view FileBytes(const std::string& file) {
  return {file.data(), file.size()};
}

inline uint64_t ReadU64(const std::string& file, std::size_t offset) {
  return ::hyleon::common::bytes::ReadU64(FileBytes(file), offset);
}

inline uint32_t ReadU32(const std::string& file, std::size_t offset) {
  return ::hyleon::common::bytes::ReadU32(FileBytes(file), offset);
}

inline uint16_t ReadU16(const std::string& file, std::size_t offset) {
  return ::hyleon::common::bytes::ReadU16(FileBytes(file), offset);
}

inline void PutU16(std::string& out, uint16_t value) {
  ::hyleon::common::bytes::WriteLittleEndian(out, value, 2);
}

inline void PutU64(std::string& out, uint64_t value) {
  ::hyleon::common::bytes::WriteU64(out, value);
}

inline std::size_t FooterOffset(const std::string& file) {
  return file.size() - kMcapFooterAndMagicBytes;
}

inline std::string WithoutSummaryPointer(std::string file) {
  const auto footer = FooterOffset(file);
  for (std::size_t index = 0; index < 8; index++) {
    file[footer + kMcapRecordPrefixBytes + index] = 0;
  }
  return file;
}

inline void PutString(std::string& out, const std::string& value) {
  PutU32(out, static_cast<uint32_t>(value.size()));
  out.append(value);
}

inline void PutRecord(std::string& out, uint8_t opcode, const std::string& payload) {
  out.push_back(static_cast<char>(opcode));
  PutU64(out, static_cast<uint64_t>(payload.size()));
  out.append(payload);
}

struct ContainerRecord {
  uint8_t opcode = 0;
  std::size_t offset = 0;
  std::string payload;
};

inline std::vector<ContainerRecord> ContainerRecords(const std::string& file) {
  std::vector<ContainerRecord> records;
  std::size_t offset = kMcapMagic.size();
  for (;;) {
    McapRecordPrefix prefix;
    if (!TryReadMcapRecordPrefix(file, offset, prefix)) {
      break;
    }
    if (offset + kMcapRecordPrefixBytes + prefix.length > file.size()) {
      break;
    }
    records.push_back(
        {prefix.opcode, offset,
         file.substr(offset + kMcapRecordPrefixBytes, static_cast<std::size_t>(prefix.length))});
    if (prefix.opcode == 0x02) {
      break;
    }
    offset += kMcapRecordPrefixBytes + static_cast<std::size_t>(prefix.length);
  }
  return records;
}

inline std::size_t CountOpcodes(const std::string& file, uint8_t opcode) {
  std::size_t count = 0;
  for (const auto& record : ContainerRecords(file)) {
    if (record.opcode == opcode) {
      count++;
    }
  }
  return count;
}

inline std::size_t DataSectionOffset(const std::string& file) {
  for (const auto& record : ContainerRecords(file)) {
    if (record.opcode == 0x0F) {
      return record.offset;
    }
  }
  return 0;
}

inline std::vector<std::string> ChannelTopics(const std::string& file) {
  std::vector<std::string> topics;
  for (const auto& record : ContainerRecords(file)) {
    if (record.opcode == 0x04) {
      topics.push_back(record.payload.substr(8, ReadU32(record.payload, 4)));
    }
  }
  return topics;
}

inline std::string ContainerStart(const std::string& profile, const std::string& library) {
  std::string out(kMcapMagic.data(), kMcapMagic.size());
  std::string header;
  PutString(header, profile);
  PutString(header, library);
  PutRecord(out, 0x01, header);
  return out;
}

inline void ContainerEnd(std::string& out, uint64_t summary_start) {
  std::string footer;
  PutU64(footer, summary_start);
  PutU64(footer, 0);
  PutU32(footer, 0);
  PutRecord(out, 0x02, footer);
  out.append(kMcapMagic.data(), kMcapMagic.size());
}

inline std::string SummaryOf(const std::string& bytes,
                             const std::vector<std::pair<uint8_t, std::string>>& records) {
  auto out = bytes;
  const auto summary_start = static_cast<uint64_t>(out.size());
  for (const auto& record : records) {
    PutRecord(out, record.first, record.second);
  }
  ContainerEnd(out, summary_start);
  return out;
}

inline std::vector<duckdb::hyleon::functions::mcap::McapMessage> ImageMessages() {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  for (int index = 0; index < 3; index++) {
    duckdb::hyleon::functions::mcap::McapMessage message;
    message.topic = index == 2 ? "/cam_1/image_raw" : "/cam_0/image_raw";
    message.schema_name = "sensor_msgs/msg/Image";
    message.schema_encoding = "ros2msg";
    message.schema_data = "uint32 height\nuint32 width\n";
    message.message_encoding = "json";
    message.log_time_ns = 1000000000LL + index;
    message.data = std::string(16, static_cast<char>('a' + index));
    messages.push_back(std::move(message));
  }
  return messages;
}

inline std::string H264Frame(bool keyframe, std::size_t payload_bytes = 1) {
  std::string frame("\x00\x00\x00\x01", 4);
  frame.push_back(static_cast<char>(keyframe ? 0x65 : 0x41));
  frame.append(payload_bytes, static_cast<char>(0x88));
  return frame;
}

struct VideoMessageFields {
  std::string topic;
  int64_t log_time_ns = 0;
  uint32_t sequence = 0;
  std::string frame;
};

inline duckdb::hyleon::functions::mcap::McapMessage CompressedVideoMessage(
    const VideoMessageFields& fields) {
  duckdb::hyleon::functions::mcap::McapMessage message;
  message.topic = fields.topic;
  message.schema_name = "foxglove.CompressedVideo";
  message.schema_encoding = "protobuf";
  message.message_encoding = "protobuf";
  message.log_time_ns = fields.log_time_ns;
  message.sequence = fields.sequence;
  message.sequence_set = true;
  message.data = duckdb::hyleon::functions::mcap::EncodeCompressedVideo(
      {.format = "h264", .data = fields.frame});
  return message;
}

struct ChunkedVideoContainer {
  std::string bytes;
  std::vector<uint64_t> chunk_offsets;
  std::vector<uint64_t> summary_chunk_offsets;
  std::size_t frame_count = 0;
};

inline ChunkedVideoContainer ChunkedVideoContainerBytes(bool reverse_chunk_indexes,
                                                        uint64_t first_log_time_ns) {
  constexpr uint16_t channel_id = 1;
  constexpr size_t chunk_count = 3;
  constexpr size_t frames_per_chunk = 2;

  ChunkedVideoContainer container;
  auto& out = container.bytes;
  out = ContainerStart("ros2", "hand-crafted");
  std::string schema;
  PutU16(schema, 1);
  PutString(schema, "foxglove.CompressedVideo");
  PutString(schema, "protobuf");
  PutU32(schema, 0);
  PutRecord(out, 0x03, schema);
  std::string channel;
  PutU16(channel, channel_id);
  PutU16(channel, 1);
  PutString(channel, "/cam_0/compressed");
  PutString(channel, "protobuf");
  PutU32(channel, 0);
  PutRecord(out, 0x04, channel);

  std::vector<std::string> chunk_indexes;
  std::size_t frame_index = 0;
  for (size_t chunk = 0; chunk < chunk_count; chunk++) {
    std::string records;
    uint64_t message_start_time = 0;
    uint64_t message_end_time = 0;
    for (size_t frame = 0; frame < frames_per_chunk; frame++) {
      const auto log_time_ns = first_log_time_ns + static_cast<uint64_t>(frame_index) * 1000ULL;
      std::string message;
      PutU16(message, channel_id);
      PutU32(message, static_cast<uint32_t>(frame_index));
      PutU64(message, log_time_ns);
      PutU64(message, log_time_ns);
      message.append(duckdb::hyleon::functions::mcap::EncodeCompressedVideo(
          {.format = "h264", .data = H264Frame(frame_index % 3 == 0, 4 + frame_index)}));
      PutRecord(records, 0x05, message);
      if (frame == 0) {
        message_start_time = log_time_ns;
      }
      message_end_time = log_time_ns;
      frame_index++;
    }
    const auto chunk_start_offset = static_cast<uint64_t>(out.size());
    std::string chunk_payload;
    PutU64(chunk_payload, message_start_time);
    PutU64(chunk_payload, message_end_time);
    PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
    PutU32(chunk_payload, 0);
    PutString(chunk_payload, "");
    PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
    chunk_payload.append(records);
    PutRecord(out, 0x06, chunk_payload);
    const auto chunk_length = static_cast<uint64_t>(out.size()) - chunk_start_offset;
    container.chunk_offsets.push_back(chunk_start_offset);
    std::string chunk_index;
    PutU64(chunk_index, message_start_time);
    PutU64(chunk_index, message_end_time);
    PutU64(chunk_index, chunk_start_offset);
    PutU64(chunk_index, chunk_length);
    std::string channel_offsets;
    PutU16(channel_offsets, channel_id);
    PutU64(channel_offsets, 0);
    PutU32(chunk_index, static_cast<uint32_t>(channel_offsets.size()));
    chunk_index.append(channel_offsets);
    PutU64(chunk_index, 0);
    PutString(chunk_index, "");
    PutU64(chunk_index, chunk_length);
    PutU64(chunk_index, chunk_length);
    chunk_indexes.push_back(std::move(chunk_index));
  }
  PutRecord(out, 0x0F, "");
  const auto summary_start = static_cast<uint64_t>(out.size());
  PutRecord(out, 0x03, schema);
  PutRecord(out, 0x04, channel);
  for (size_t index = 0; index < chunk_indexes.size(); index++) {
    const auto written = reverse_chunk_indexes ? chunk_indexes.size() - 1 - index : index;
    PutRecord(out, 0x08, chunk_indexes[written]);
    container.summary_chunk_offsets.push_back(container.chunk_offsets[written]);
  }
  ContainerEnd(out, summary_start);
  container.frame_count = frame_index;
  return container;
}

inline ChunkedVideoContainer ChunkedVideoContainerBytes(bool reverse_chunk_indexes) {
  return ChunkedVideoContainerBytes(reverse_chunk_indexes, 1000000000ULL);
}

enum class TopicIndexFlavor : uint8_t {
  MessageIndex,
  NoChunkIndex,
  TruncatedIndexRecord,
  RaggedIndexEntries,
};

struct TopicIndexContainer {
  std::string bytes;
  uint64_t first_log_time_ns = 0;
  uint64_t last_log_time_ns = 0;
  std::size_t message_index_offset_position = 0;
  std::size_t message_index_length_position = 0;
};

struct TopicIndexChunkRecord {
  uint64_t start_offset;
  uint64_t length;
};

inline TopicIndexChunkRecord AppendTopicIndexChunk(std::string& out, uint16_t channel_id,
                                                   const std::array<uint64_t, 2>& log_times) {
  std::string records;
  uint32_t sequence = 0;
  for (const auto log_time : log_times) {
    std::string message;
    PutU16(message, channel_id);
    PutU32(message, sequence++);
    PutU64(message, log_time);
    PutU64(message, log_time);
    message.append("pixel");
    PutRecord(records, 0x05, message);
  }
  const auto chunk_start_offset = static_cast<uint64_t>(out.size());
  std::string chunk_payload;
  PutU64(chunk_payload, log_times[0]);
  PutU64(chunk_payload, log_times[1]);
  PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
  PutString(chunk_payload, "");
  PutU64(chunk_payload, static_cast<uint64_t>(records.size()));
  chunk_payload.append(records);
  PutRecord(out, 0x06, chunk_payload);
  return {chunk_start_offset, static_cast<uint64_t>(out.size()) - chunk_start_offset};
}

inline TopicIndexContainer TopicIndexContainerBytes(TopicIndexFlavor flavor) {
  constexpr uint16_t channel_id = 1;
  constexpr uint16_t schema_id = 1;
  const std::array<uint64_t, 2> log_times{1000000000ULL, 1000000005ULL};

  TopicIndexContainer container;
  auto& out = container.bytes;
  out = ContainerStart("ros2", "hand-crafted");
  std::string schema;
  PutU16(schema, schema_id);
  PutString(schema, "sensor_msgs/msg/Image");
  PutString(schema, "ros2msg");
  PutU32(schema, 0);
  PutRecord(out, 0x03, schema);
  std::string channel;
  PutU16(channel, channel_id);
  PutU16(channel, schema_id);
  PutString(channel, "/cam_0/image_raw");
  PutString(channel, "cdr");
  PutU32(channel, 0);
  PutRecord(out, 0x04, channel);

  const TopicIndexChunkRecord chunk = AppendTopicIndexChunk(out, channel_id, log_times);
  const auto chunk_start_offset = chunk.start_offset;
  const auto chunk_length = chunk.length;

  std::string entries;
  for (const auto log_time : log_times) {
    PutU64(entries, log_time);
    PutU64(entries, 0);
  }
  auto records_length = static_cast<uint32_t>(entries.size());
  if (flavor == TopicIndexFlavor::RaggedIndexEntries) {
    records_length -= 4;
  }
  std::string index_payload;
  PutU16(index_payload, channel_id);
  PutU32(index_payload, records_length);
  index_payload.append(entries);
  const auto index_start_offset = static_cast<uint64_t>(out.size());
  PutRecord(out, 0x07, index_payload);
  const auto index_record_length = static_cast<uint64_t>(out.size()) - index_start_offset;

  PutRecord(out, 0x0F, "");

  const auto summary_start = static_cast<uint64_t>(out.size());
  PutRecord(out, 0x03, schema);
  PutRecord(out, 0x04, channel);
  if (flavor != TopicIndexFlavor::NoChunkIndex) {
    std::string chunk_index;
    PutU64(chunk_index, log_times[0]);
    PutU64(chunk_index, log_times[1]);
    PutU64(chunk_index, chunk_start_offset);
    PutU64(chunk_index, chunk_length);
    std::string offsets;
    PutU16(offsets, channel_id);
    PutU64(offsets, index_start_offset);
    PutU32(chunk_index, static_cast<uint32_t>(offsets.size()));
    chunk_index.append(offsets);
    const auto index_window = flavor == TopicIndexFlavor::TruncatedIndexRecord
                                  ? index_record_length - 3
                                  : index_record_length;
    PutU64(chunk_index, index_window);
    PutString(chunk_index, "");
    PutU64(chunk_index, chunk_length);
    PutU64(chunk_index, chunk_length);
    container.message_index_offset_position = out.size() + 9 + 32 + 4 + 2;
    container.message_index_length_position = out.size() + 9 + 32 + 4 + 10;
    PutRecord(out, 0x08, chunk_index);
  }
  std::string statistics;
  PutU64(statistics, 2);
  PutU16(statistics, 1);
  PutU32(statistics, 1);
  PutU32(statistics, 0);
  PutU32(statistics, 0);
  PutU32(statistics, 1);
  PutU64(statistics, log_times[0]);
  PutU64(statistics, log_times[1]);
  PutU32(statistics, 10);
  PutU16(statistics, channel_id);
  PutU64(statistics, 2);
  PutRecord(out, 0x0B, statistics);
  ContainerEnd(out, summary_start);

  container.first_log_time_ns = log_times.front();
  container.last_log_time_ns = log_times.back();
  return container;
}

inline void WriteBytes(const std::string& path, std::string_view bytes) {
  std::ofstream output(path, std::ios::binary);
  if (!output) {
    throw std::runtime_error("cannot open " + path);
  }
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!output) {
    throw std::runtime_error("cannot write " + path);
  }
}

struct MessageSchema {
  const char* name = nullptr;
  const char* data = nullptr;
  const char* encoding = "ros2msg";
  const char* message_encoding = "cdr";
};

struct SchemaMessageFields {
  std::string topic;
  int64_t log_time_ns = 0;
  std::string data;
  int64_t publish_time_ns = 0;
  uint32_t sequence = 0;
  bool sequence_set = false;
};

inline duckdb::hyleon::functions::mcap::McapMessage SchemaMessage(
    const MessageSchema& schema, const SchemaMessageFields& fields) {
  duckdb::hyleon::functions::mcap::McapMessage message;
  message.topic = fields.topic;
  message.schema_name = schema.name;
  message.schema_encoding = schema.encoding;
  message.schema_data = schema.data;
  message.message_encoding = schema.message_encoding;
  message.log_time_ns = fields.log_time_ns;
  message.publish_time_ns = fields.publish_time_ns;
  message.sequence = fields.sequence;
  message.sequence_set = fields.sequence_set;
  message.data = fields.data;
  return message;
}

struct ImageMessageFields {
  std::string topic = "/cam_0/image_raw";
  const char* message_encoding = "cdr";
  int64_t log_time_ns = 0;
  std::string data;
  int64_t publish_time_ns = 0;
  uint32_t sequence = 0;
  bool sequence_set = false;
};

inline duckdb::hyleon::functions::mcap::McapMessage ImageMessage(const ImageMessageFields& fields) {
  return SchemaMessage({.name = "sensor_msgs/msg/Image",
                        .data = "uint32 height\nuint32 width\n",
                        .message_encoding = fields.message_encoding},
                       {.topic = fields.topic,
                        .log_time_ns = fields.log_time_ns,
                        .data = fields.data,
                        .publish_time_ns = fields.publish_time_ns,
                        .sequence = fields.sequence,
                        .sequence_set = fields.sequence_set});
}

inline void WriteMcapFile(const std::string& path,
                          const std::vector<duckdb::hyleon::functions::mcap::McapMessage>& messages,
                          const std::string& profile = "ros2") {
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap(messages, profile, "hyleon"));
}

class CdrWriter {
public:
  void Align(size_t alignment) {
    while (body_.size() % alignment != 0) {
      body_.push_back('\0');
    }
  }

  void U32(uint32_t value) {
    Align(4);
    ::hyleon::common::bytes::WriteU32(body_, value);
  }

  void String(const std::string& text) {
    U32(static_cast<uint32_t>(text.size() + 1));
    body_.append(text);
    body_.push_back('\0');
  }

  void Bool(bool value) {
    body_.push_back(static_cast<char>(value ? 1 : 0));
  }

  void F64(double value) {
    Align(8);
    ::hyleon::common::bytes::WriteF64(body_, value);
  }

  void Bytes(const std::string& bytes) {
    U32(static_cast<uint32_t>(bytes.size()));
    body_.append(bytes);
  }

  [[nodiscard]] std::string Payload() const {
    return std::string("\x00\x01\x00\x00", 4) + body_;
  }

private:
  std::string body_;
};

class MemoryFileHandle : public duckdb::FileHandle {
public:
  MemoryFileHandle(duckdb::FileSystem& file_system, const std::string& path,
                   duckdb::FileOpenFlags flags, std::shared_ptr<std::string> content)
      : FileHandle(file_system, path, std::move(flags)), content(std::move(content)) {}
  void Close() override {}

  std::shared_ptr<std::string> content;
  duckdb::idx_t position = 0;
};

class MemoryFileSystem : public duckdb::FileSystem {
public:
  static constexpr const char* kPrefix = "memory://";

  [[nodiscard]] std::string GetName() const override {
    return "memory";
  }

  bool CanHandleFile(const std::string& path) override {
    return duckdb::StringUtil::StartsWith(path, kPrefix);
  }

  duckdb::unique_ptr<duckdb::FileHandle> OpenFile(
      const std::string& path, duckdb::FileOpenFlags flags,
      [[maybe_unused]] duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    if (flags.OpenForWriting()) {
      contents_[path] = std::make_shared<std::string>();
    }
    const auto found = contents_.find(path);
    if (found == contents_.end()) {
      throw duckdb::IOException("the file %s was never written", path);
    }
    return duckdb::make_uniq<MemoryFileHandle>(*this, path, flags, found->second);
  }

  bool FileExists(const std::string& path,
                  [[maybe_unused]] duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    return contents_.find(path) != contents_.end();
  }

  bool DirectoryExists([[maybe_unused]] const std::string& path,
                       [[maybe_unused]] duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    return false;
  }

  bool IsPipe([[maybe_unused]] const std::string& path,
              [[maybe_unused]] duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    return false;
  }

  void RemoveFile(const std::string& path,
                  [[maybe_unused]] duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    contents_.erase(path);
  }

  bool TryRemoveFile(const std::string& path,
                     [[maybe_unused]] duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    return contents_.erase(path) > 0;
  }

  int64_t Write(duckdb::FileHandle& handle, void* buffer, int64_t nr_bytes) override {
    auto& file = handle.Cast<MemoryFileHandle>();
    file.content->append(static_cast<char*>(buffer), static_cast<size_t>(nr_bytes));
    file.position = file.content->size();
    return nr_bytes;
  }

  int64_t Read(duckdb::FileHandle& handle, void* buffer, int64_t nr_bytes) override {
    auto& file = handle.Cast<MemoryFileHandle>();
    const auto remaining = file.content->size() - file.position;
    const auto read = std::min<duckdb::idx_t>(static_cast<duckdb::idx_t>(nr_bytes), remaining);
    std::memcpy(buffer, std::string_view(*file.content).substr(file.position).data(), read);
    file.position += read;
    return static_cast<int64_t>(read);
  }

  [[nodiscard]] const std::string& Content(const std::string& path) const {
    return *contents_.at(path);
  }

private:
  std::map<std::string, std::shared_ptr<std::string>> contents_;
};

}
