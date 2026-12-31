#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "duckdb/common/file_system.hpp"

namespace hyleon::sql {

using duckdb::FileHandle;
using duckdb::FileSystem;
using duckdb::idx_t;
using duckdb::unique_ptr;

struct McapMessage {
  std::string_view payload_view;

  std::string topic;
  std::string schema_name;
  std::string schema_encoding;
  std::string schema_data;
  std::string message_encoding;
  int64_t log_time_ns = 0;
  int64_t publish_time_ns = 0;
  uint32_t sequence = 0;
  bool sequence_set = false;
  std::map<std::string, std::string> channel_metadata;
  std::string data;
};

struct McapHeaderFields {
  std::string profile;
  std::string library;
};

[[nodiscard]] uint16_t McapRecordId(uint64_t ordinal, const char* field);

class McapStreamWriter {
public:
  McapStreamWriter() = default;
  ~McapStreamWriter();

  McapStreamWriter(const McapStreamWriter&) = delete;
  McapStreamWriter& operator=(const McapStreamWriter&) = delete;
  McapStreamWriter(McapStreamWriter&&) = delete;
  McapStreamWriter& operator=(McapStreamWriter&&) = delete;

  void Open(FileSystem& fs, const std::string& path, const McapHeaderFields& header, bool append);

  void Write(const McapMessage& message);

  void DeclareSchema(uint16_t schema_id, const std::string& name, const std::string& encoding,
                     const std::string& data);

  void DeclareChannel(uint16_t channel_id, const std::string& topic, uint16_t schema_id,
                      const std::string& message_encoding,
                      const std::map<std::string, std::string>& metadata);

  void Finish();

private:
  void WriteRecord(uint8_t opcode, const std::string& payload);
  void FlushChunk();
  std::string& ChunkRecords();
  void WriteSummary();
  [[nodiscard]] uint16_t NextSchemaId() const;
  [[nodiscard]] uint16_t NextChannelId() const;
  void OpenForAppend(FileSystem& fs, const std::string& path);
  void StageBytes(FileHandle& staged, const char* data, idx_t size);
  void ReplaySchema(const std::string& payload, bool in_summary,
                    std::set<uint16_t>& summarised_schemas);
  void ReplayChannel(const std::string& payload, bool in_summary,
                     std::set<uint16_t>& summarised_channels);
  void ReplayAttachment(const std::string& payload, uint64_t record_offset);
  void ReplayMetadata(const std::string& payload, uint64_t record_offset);
  void ReplayChunkIndex(const std::string& payload);
  void ReplayStatistics(const std::string& payload);

  struct ChunkIndexInfo {
    uint64_t start_time_ns = 0;
    uint64_t end_time_ns = 0;
    uint64_t chunk_start_offset = 0;
    uint64_t chunk_length = 0;
    uint64_t message_index_length = 0;
    uint64_t compressed_size = 0;
    uint64_t uncompressed_size = 0;
    std::map<uint16_t, uint64_t> message_index_offsets;
  };

  unique_ptr<FileHandle> file_;
  std::string path_;
  std::string staged_path_;
  McapMessage last_identity_;
  std::string last_schema_key_;
  std::string last_channel_key_;
  std::map<std::string, uint16_t> schema_ids_;
  std::map<uint16_t, std::string> schema_keys_;
  std::map<std::string, uint16_t> channel_ids_;
  std::map<uint16_t, std::string> channel_keys_;
  std::vector<std::string> schema_payloads_;
  std::vector<std::string> channel_payloads_;
  std::vector<std::string> attachment_index_payloads_;
  std::vector<std::string> metadata_index_payloads_;
  std::map<uint16_t, uint64_t> channel_counts_;
  std::string chunk_records_;
  std::vector<std::pair<uint16_t, std::pair<uint64_t, uint64_t>>> chunk_entries_;
  uint64_t chunk_start_time_ns_ = 0;
  uint64_t chunk_end_time_ns_ = 0;
  std::vector<ChunkIndexInfo> chunk_indexes_;
  uint64_t sequence_ = 0;
  uint64_t message_count_ = 0;
  uint64_t start_time_ns_ = 0;
  uint64_t end_time_ns_ = 0;
  uint64_t offset_ = 0;
  bool finished_ = false;
  bool last_identity_valid_ = false;
  bool chunk_open_ = false;
  bool message_written_ = false;
  uint32_t data_crc_ = 0xffffffffU;
};

std::string WriteMcap(const std::vector<McapMessage>& messages, const std::string& profile,
                      const std::string& library);

}
