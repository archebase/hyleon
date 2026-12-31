#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

namespace hyleon::media {

using duckdb::InvalidInputException;
using hyleon::common::ReadU8;

constexpr uint64_t kH264SpsMaxSamples = 16384;

class H264SpsBits {
public:
  explicit H264SpsBits(std::string_view rbsp_p) : data(rbsp_p), size_bits(rbsp_p.size() * 8) {}

  void Seek(size_t bit_p) {
    bit = bit_p;
  }

  uint32_t Read(unsigned count) {
    if (count > 32 || bit + count > size_bits) {
      throw InvalidInputException("h264: SPS ends inside a %u bit field", count);
    }
    uint32_t result = 0;
    for (unsigned index = 0; index < count; index++) {
      const auto at = bit++;
      result =
          (result << 1U) | ((static_cast<uint32_t>(ReadU8(data, at / 8)) >> (7 - at % 8)) & 1U);
    }
    return result;
  }

  void Skip(size_t count) {
    if (bit + count > size_bits) {
      throw InvalidInputException("h264: SPS ends inside a %zu bit field", count);
    }
    bit += count;
  }

  uint32_t Ue() {
    unsigned zeros = 0;
    while (Read(1) == 0) {
      if (++zeros > 31) {
        throw InvalidInputException("h264: SPS contains an exp-Golomb value longer than 32 bits");
      }
    }
    const uint32_t rest = zeros > 0 ? Read(zeros) : 0;
    return (static_cast<uint32_t>(1) << zeros) - 1 + rest;
  }

  int32_t Se() {
    const uint32_t code = Ue();
    if ((code & 1U) != 0) {
      return static_cast<int32_t>((code + 1) / 2);
    }
    return -static_cast<int32_t>(code / 2);
  }

private:
  std::string_view data;
  size_t size_bits;
  size_t bit = 0;
};

inline bool H264SpsProfileHasChromaInfo(uint32_t profile_idc) {
  switch (profile_idc) {
    case 100:
    case 110:
    case 122:
    case 244:
    case 44:
    case 83:
    case 86:
    case 118:
    case 128:
    case 138:
    case 139:
    case 134:
    case 135:
      return true;
    default:
      return false;
  }
}

inline void H264SpsSkipScalingList(H264SpsBits& bits, int size) {
  int last_scale = 8;
  int next_scale = 8;
  for (int index = 0; index < size; index++) {
    if (next_scale != 0) {
      const auto delta_scale = bits.Se();
      next_scale = (last_scale + delta_scale + 256) % 256;
    }
    if (next_scale != 0) {
      last_scale = next_scale;
    }
  }
}

inline std::string H264SpsRbspOf(std::string_view nal) {
  std::string rbsp;
  rbsp.reserve(nal.size());
  int zeros = 0;
  for (size_t index = 1; index < nal.size(); index++) {
    const auto byte = ReadU8(nal, index);
    if (zeros >= 2 && byte == 0x03) {
      zeros = 0;
      continue;
    }
    rbsp.push_back(static_cast<char>(byte));
    zeros = byte == 0 ? zeros + 1 : 0;
  }
  return rbsp;
}

struct H264SpsField {
  const char* name;
  uint32_t units_minus_one;
  uint32_t field_factor;
};

inline uint64_t H264SpsSamples(const H264SpsField& field) {
  const uint64_t units = static_cast<uint64_t>(field.units_minus_one) + 1;
  const uint64_t samples = units * 16 * static_cast<uint64_t>(field.field_factor);
  if (samples > kH264SpsMaxSamples) {
    throw InvalidInputException(
        "h264: SPS %s = %u describes a %llu sample picture, above the %llu limit", field.name,
        field.units_minus_one, samples, kH264SpsMaxSamples);
  }
  return samples;
}

inline uint64_t H264SpsCropUnits(uint32_t before, uint32_t after, const char* field_before,
                                 const char* field_after) {
  if (before > kH264SpsMaxSamples || after > kH264SpsMaxSamples) {
    throw InvalidInputException("h264: SPS %s = %u and %s = %u exceed the %llu unit limit",
                                field_before, before, field_after, after, kH264SpsMaxSamples);
  }
  return static_cast<uint64_t>(before) + static_cast<uint64_t>(after);
}

struct H264SpsDimensions {
  int32_t width;
  int32_t height;
};

inline H264SpsDimensions ParseH264SpsDimensions(std::string_view nal) {
  if (nal.size() < 4) {
    throw InvalidInputException("h264: SPS of %zu bytes is too short to parse", nal.size());
  }
  const auto rbsp = H264SpsRbspOf(nal);
  H264SpsBits bits(rbsp);

  const auto profile_idc = bits.Read(8);
  bits.Skip(16);
  bits.Ue();
  uint32_t chroma_format_idc = 1;
  uint32_t separate_colour_plane = 0;
  if (H264SpsProfileHasChromaInfo(profile_idc)) {
    chroma_format_idc = bits.Ue();
    if (chroma_format_idc > 3) {
      throw InvalidInputException("h264: SPS chroma_format_idc = %u is outside the 0..3 range",
                                  chroma_format_idc);
    }
    if (chroma_format_idc == 3) {
      separate_colour_plane = bits.Read(1);
    }
    bits.Ue();
    bits.Ue();
    bits.Skip(1);
    if (bits.Read(1) != 0) {
      const int lists = chroma_format_idc == 3 ? 12 : 8;
      for (int index = 0; index < lists; index++) {
        if (bits.Read(1) != 0) {
          H264SpsSkipScalingList(bits, index < 6 ? 16 : 64);
        }
      }
    }
  }

  bits.Ue();
  const auto pic_order_cnt_type = bits.Ue();
  if (pic_order_cnt_type == 0) {
    bits.Ue();
  } else if (pic_order_cnt_type == 1) {
    bits.Skip(1);
    bits.Se();
    bits.Se();
    const auto cycle = bits.Ue();
    for (uint32_t index = 0; index < cycle; index++) {
      bits.Se();
    }
  }

  bits.Ue();
  bits.Skip(1);
  const auto pic_width_in_mbs_minus1 = bits.Ue();
  const auto pic_height_in_map_units_minus1 = bits.Ue();
  const auto frame_mbs_only = bits.Read(1);
  if (frame_mbs_only == 0) {
    bits.Skip(1);
  }
  bits.Skip(1);
  uint32_t crop_left = 0;
  uint32_t crop_right = 0;
  uint32_t crop_top = 0;
  uint32_t crop_bottom = 0;
  if (bits.Read(1) != 0) {
    crop_left = bits.Ue();
    crop_right = bits.Ue();
    crop_top = bits.Ue();
    crop_bottom = bits.Ue();
  }

  const uint64_t width_in_samples =
      H264SpsSamples({"pic_width_in_mbs_minus1", pic_width_in_mbs_minus1, 1});
  const uint64_t height_in_samples = H264SpsSamples(
      {"pic_height_in_map_units_minus1", pic_height_in_map_units_minus1, 2 - frame_mbs_only});
  int crop_unit_x = 1;
  int crop_unit_y = 2 - static_cast<int>(frame_mbs_only);
  if (separate_colour_plane == 0 && chroma_format_idc != 0) {
    crop_unit_x = chroma_format_idc == 3 ? 1 : 2;
    crop_unit_y = (chroma_format_idc == 1 ? 2 : 1) * (2 - static_cast<int>(frame_mbs_only));
  }
  const uint64_t crop_samples_x =
      H264SpsCropUnits(crop_left, crop_right, "crop_left", "crop_right") *
      static_cast<uint64_t>(crop_unit_x);
  const uint64_t crop_samples_y =
      H264SpsCropUnits(crop_top, crop_bottom, "crop_top", "crop_bottom") *
      static_cast<uint64_t>(crop_unit_y);
  const int64_t cropped_width =
      static_cast<int64_t>(width_in_samples) - static_cast<int64_t>(crop_samples_x);
  const int64_t cropped_height =
      static_cast<int64_t>(height_in_samples) - static_cast<int64_t>(crop_samples_y);
  if (cropped_width <= 0 || cropped_height <= 0) {
    throw InvalidInputException("h264: SPS cropping leaves a %lldx%lld picture", cropped_width,
                                cropped_height);
  }
  return {static_cast<int32_t>(cropped_width), static_cast<int32_t>(cropped_height)};
}

}
