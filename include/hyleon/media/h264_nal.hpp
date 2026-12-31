#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb/common/exception.hpp"

namespace hyleon::media {

using duckdb::InvalidInputException;

inline constexpr int kH264NalTypeSlice = 1;
inline constexpr int kH264NalTypeIdrSlice = 5;
inline constexpr int kH264NalTypeSps = 7;
inline constexpr int kH264NalTypePps = 8;
inline constexpr int kH264NalTypeAud = 9;

struct H264NalUnit {
  size_t begin = 0;
  size_t header = 0;
  size_t end = 0;
  int type = 0;
};

inline constexpr std::array<char, 4> kH264StartCode = {'\x00', '\x00', '\x00', '\x01'};

inline void AppendH264StartCode(std::string& annexb) {
  annexb.append(kH264StartCode.data(), kH264StartCode.size());
}

inline size_t H264StartCodeLength(std::string_view annexb, size_t at) {
  if (annexb.size() >= at + 4 && annexb[at] == 0 && annexb[at + 1] == 0 && annexb[at + 2] == 0 &&
      annexb[at + 3] == 1) {
    return 4;
  }
  if (annexb.size() >= at + 3 && annexb[at] == 0 && annexb[at + 1] == 0 && annexb[at + 2] == 1) {
    return 3;
  }
  return 0;
}

inline std::vector<H264NalUnit> H264NalUnits(std::string_view annexb) {
  std::vector<H264NalUnit> units;
  size_t position = 0;
  while (position < annexb.size()) {
    const auto start_code = H264StartCodeLength(annexb, position);
    if (start_code == 0) {
      position++;
      continue;
    }
    H264NalUnit unit;
    unit.begin = position;
    unit.header = position + start_code;
    if (unit.header >= annexb.size()) {
      throw InvalidInputException("h264: start code at byte %zu carries no NAL unit", position);
    }
    unit.type =
        static_cast<int>(static_cast<uint32_t>(static_cast<uint8_t>(annexb[unit.header])) & 0x1FU);
    size_t next = unit.header;
    while (next < annexb.size() && H264StartCodeLength(annexb, next) == 0) {
      next++;
    }
    size_t end = next;
    while (end > unit.header && annexb[end - 1] == 0) {
      end--;
    }
    if (end == unit.header) {
      throw InvalidInputException("h264: empty NAL unit at byte %zu", unit.begin);
    }
    unit.end = end;
    units.push_back(unit);
    position = next;
  }
  return units;
}

inline std::string_view H264NalPayload(std::string_view annexb, const H264NalUnit& unit) {
  return annexb.substr(unit.header, unit.end - unit.header);
}

inline const H264NalUnit* H264FirstNalOfType(const std::vector<H264NalUnit>& units, int type) {
  for (const auto& unit : units) {
    if (unit.type == type) {
      return &unit;
    }
  }
  return nullptr;
}

}
