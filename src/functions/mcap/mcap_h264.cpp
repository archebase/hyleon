#include "duckdb/hyleon/functions/mcap/mcap_h264.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/media/h264_nal.hpp"
#include "duckdb/hyleon/media/h264_sps.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::mcap {
namespace {

std::string AvccToAnnexB(std::string_view access_unit) {
  std::string annexb;
  annexb.reserve(access_unit.size() + 64);
  size_t pos = 0;
  while (pos < access_unit.size()) {
    if (access_unit.size() - pos < 4) {
      throw InvalidInputException("h264: %zu trailing bytes cannot hold a NAL length prefix",
                                  access_unit.size() - pos);
    }
    const uint32_t nal_size = ReadBigEndianU32(access_unit, pos);
    if (nal_size == 0 || nal_size > access_unit.size() - pos - 4) {
      throw InvalidInputException("h264: NAL length prefix %u overflows a %zu byte access unit",
                                  nal_size, access_unit.size());
    }
    const auto nal = access_unit.substr(pos + 4, nal_size);
    if ((static_cast<uint32_t>(ReadU8(nal, 0)) & 0x80U) != 0 ||
        (static_cast<uint32_t>(ReadU8(nal, 0)) & 0x1fU) == 0) {
      throw InvalidInputException(
          "h264: %u byte NAL does not start with a forbidden_zero_bit-clear header", nal_size);
    }
    AppendH264StartCode(annexb);
    annexb.append(nal.data(), nal.size());
    pos += 4 + static_cast<size_t>(nal_size);
  }
  return annexb;
}

}

std::string H264AnnexB(std::string_view access_unit) {
  if (H264StartCodeLength(access_unit, 0) > 0) {
    return std::string(access_unit);
  }
  return AvccToAnnexB(access_unit);
}

McapH264Scan ScanH264(std::string_view annexb) {
  McapH264Scan scan;
  if (H264StartCodeLength(annexb, 0) == 0) {
    throw InvalidInputException("h264: access unit does not start with an Annex-B start code");
  }
  for (const auto& unit : H264NalUnits(annexb)) {
    const auto nal = H264NalPayload(annexb, unit);
    if ((static_cast<uint32_t>(ReadU8(nal, 0)) & 0x80U) != 0) {
      throw InvalidInputException("h264: NAL header has forbidden_zero_bit set");
    }
    const auto type = unit.type;
    if (type == kH264NalTypeIdrSlice) {
      scan.has_idr = true;
    } else if (type == kH264NalTypeSps && scan.sps.empty()) {
      const auto dims = ParseH264SpsDimensions(nal);
      scan.width = dims.width;
      scan.height = dims.height;
      scan.sps = nal;
    } else if (type == kH264NalTypePps && scan.pps.empty()) {
      scan.pps = nal;
    }
  }
  return scan;
}

void McapH264ParameterSets::Merge(std::string_view annexb) {
  const auto scan = ScanH264(annexb);
  if (!scan.sps.empty()) {
    sps = std::string(scan.sps);
  }
  if (!scan.pps.empty()) {
    pps = std::string(scan.pps);
  }
}

std::size_t McapH264PrefixBytes(const McapH264ParameterSets& sets) {
  std::size_t bytes = 0;
  for (const auto& prefix : std::array<const std::string*, 2>{&sets.sps, &sets.pps}) {
    if (!prefix->empty()) {
      bytes += kH264StartCode.size() + prefix->size();
    }
  }
  return bytes;
}

void AppendMcapH264Prefixes(std::string& out, const McapH264ParameterSets& sets) {
  for (const auto& prefix : std::array<const std::string*, 2>{&sets.sps, &sets.pps}) {
    if (prefix->empty()) {
      continue;
    }
    AppendH264StartCode(out);
    out.append(prefix->data(), prefix->size());
  }
}

std::string McapH264Segment(const McapH264ParameterSets& sets,
                            std::span<const std::string_view> payloads) {
  std::size_t size = McapH264PrefixBytes(sets);
  for (const auto payload : payloads) {
    size += payload.size();
  }
  std::string segment;
  segment.reserve(size);
  AppendMcapH264Prefixes(segment, sets);
  for (const auto payload : payloads) {
    segment.append(payload.data(), payload.size());
  }
  return segment;
}

}
