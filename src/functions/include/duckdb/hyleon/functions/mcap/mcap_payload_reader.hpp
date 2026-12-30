#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::mcap {

class McapPayloadReader : public LittleEndianByteCursor {
public:
  explicit McapPayloadReader(std::string_view payload)
      : LittleEndianByteCursor(payload, "mcap: record") {}
};

inline std::vector<std::pair<std::string, std::string>> ReadMcapStringMap(
    McapPayloadReader& cursor) {
  std::vector<std::pair<std::string, std::string>> entries;
  const auto entries_bytes = cursor.Take(cursor.U32());
  McapPayloadReader entries_cursor(entries_bytes);
  while (entries_cursor.Remaining() > 0) {
    auto key = std::string(entries_cursor.String());
    auto value = std::string(entries_cursor.String());
    entries.emplace_back(std::move(key), std::move(value));
  }
  return entries;
}

inline std::vector<std::pair<uint16_t, uint64_t>> ReadMcapChannelU64Map(McapPayloadReader& cursor) {
  std::vector<std::pair<uint16_t, uint64_t>> entries;
  const auto map_bytes = cursor.U32();
  uint32_t consumed = 0;
  while (consumed + 10 <= map_bytes) {
    const auto channel_id = cursor.U16();
    entries.emplace_back(channel_id, cursor.U64());
    consumed += 10;
  }
  if (map_bytes > consumed) {
    cursor.Take(map_bytes - consumed);
  }
  return entries;
}

}
