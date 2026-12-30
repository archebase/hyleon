#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "hyleon/common/bytes/little_endian.hpp"
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::mcap {

inline constexpr std::array<char, 8> kMcapMagic = {'\x89', 'M', 'C', 'A', 'P', '0', '\r', '\n'};
inline constexpr size_t kMcapMagicBytes = kMcapMagic.size();
inline constexpr size_t kMcapRecordPrefixBytes = 9;
inline constexpr size_t kMcapFooterRecordBytes = 29;
inline constexpr size_t kMcapFooterAndMagicBytes = kMcapFooterRecordBytes + kMcapMagicBytes;

inline constexpr uint8_t kMcapOpHeader = 0x01;
inline constexpr uint8_t kMcapOpFooter = 0x02;
inline constexpr uint8_t kMcapOpSchema = 0x03;
inline constexpr uint8_t kMcapOpChannel = 0x04;
inline constexpr uint8_t kMcapOpMessage = 0x05;
inline constexpr uint8_t kMcapOpChunk = 0x06;
inline constexpr uint8_t kMcapOpMessageIndex = 0x07;
inline constexpr uint8_t kMcapOpChunkIndex = 0x08;
inline constexpr uint8_t kMcapOpAttachment = 0x09;
inline constexpr uint8_t kMcapOpAttachmentIndex = 0x0A;
inline constexpr uint8_t kMcapOpStatistics = 0x0B;
inline constexpr uint8_t kMcapOpMetadata = 0x0C;
inline constexpr uint8_t kMcapOpMetadataIndex = 0x0D;
inline constexpr uint8_t kMcapOpDataEnd = 0x0F;

struct McapRecordPrefix {
  uint8_t opcode = 0;
  uint64_t length = 0;
};

inline bool TryReadMcapRecordPrefix(std::string_view bytes, size_t offset, McapRecordPrefix& out) {
  if (bytes.size() < kMcapRecordPrefixBytes || offset > bytes.size() - kMcapRecordPrefixBytes) {
    return false;
  }
  out.opcode = static_cast<uint8_t>(bytes[offset]);
  out.length = ReadU64(bytes, offset + 1);
  return true;
}

}
