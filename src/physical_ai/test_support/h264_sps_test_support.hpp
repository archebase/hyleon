#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::testing {

class SpsBitWriter {
public:
  void Bit(uint32_t bit) {
    bits_.push_back((bit & 1U) != 0);
  }

  void Bits(uint32_t count, uint64_t value) {
    for (uint32_t index = count; index > 0; index--) {
      Bit(static_cast<uint32_t>((value >> (index - 1)) & 1U));
    }
  }

  void Ue(uint32_t value) {
    const auto code = static_cast<uint64_t>(value) + 1;
    uint32_t width = 0;
    while ((code >> width) != 1) {
      width++;
    }
    Bits(width, 0);
    Bits(width + 1, code);
  }

  [[nodiscard]] std::string Bytes() const {
    std::string bytes;
    bytes.reserve((bits_.size() + 7) / 8);
    for (size_t index = 0; index < bits_.size(); index += 8) {
      uint32_t byte = 0;
      for (size_t offset = 0; offset < 8; offset++) {
        const bool bit = index + offset < bits_.size() && bits_[index + offset];
        byte = (byte << 1U) | (bit ? 1U : 0U);
      }
      bytes.push_back(static_cast<char>(byte));
    }
    return bytes;
  }

private:
  std::vector<bool> bits_;
};

struct SpsProfile {
  uint8_t profile_idc = 66;
  uint8_t constraint_flags = 0;
  uint8_t level_idc = 30;
  uint32_t chroma_format_idc = 1;
  uint32_t separate_colour_plane = 0;
  uint32_t bit_depth_luma_minus8 = 0;
  uint32_t bit_depth_chroma_minus8 = 0;
};

inline bool SpsProfileHasChromaInfo(uint32_t profile_idc) {
  switch (profile_idc) {
    case 44:
    case 83:
    case 86:
    case 100:
    case 110:
    case 118:
    case 122:
    case 128:
    case 134:
    case 135:
    case 138:
    case 139:
    case 244:
      return true;
    default:
      return false;
  }
}

inline std::string SpsEmulationPrevent(std::string_view rbsp) {
  std::string escaped;
  escaped.reserve(rbsp.size());
  int zeros = 0;
  for (const char byte : rbsp) {
    const auto value = static_cast<uint8_t>(byte);
    if (zeros >= 2 && value <= 3) {
      escaped.push_back(static_cast<char>(0x03));
      zeros = 0;
    }
    escaped.push_back(byte);
    zeros = value == 0 ? zeros + 1 : 0;
  }
  return escaped;
}

struct SpsParameters {
  SpsProfile profile{};
  uint32_t pic_width_in_mbs_minus1 = 0;
  uint32_t pic_height_in_map_units_minus1 = 0;
  uint32_t crop_left = 0;
  uint32_t crop_right = 0;
  uint32_t crop_top = 0;
  uint32_t crop_bottom = 0;
  bool frame_mbs_only = true;

  [[nodiscard]] bool Cropping() const {
    return crop_left != 0 || crop_right != 0 || crop_top != 0 || crop_bottom != 0;
  }
};

inline std::string SpsRbsp(const SpsParameters& parameters) {
  const auto& profile = parameters.profile;
  SpsBitWriter writer;
  writer.Bits(8, profile.profile_idc);
  writer.Bits(8, profile.constraint_flags);
  writer.Bits(8, profile.level_idc);
  writer.Ue(0);
  if (SpsProfileHasChromaInfo(profile.profile_idc)) {
    writer.Ue(profile.chroma_format_idc);
    if (profile.chroma_format_idc == 3) {
      writer.Bit(profile.separate_colour_plane);
    }
    writer.Ue(profile.bit_depth_luma_minus8);
    writer.Ue(profile.bit_depth_chroma_minus8);
    writer.Bit(0);
    writer.Bit(0);
  }
  writer.Ue(0);
  writer.Ue(2);
  writer.Ue(1);
  writer.Bit(0);
  writer.Ue(parameters.pic_width_in_mbs_minus1);
  writer.Ue(parameters.pic_height_in_map_units_minus1);
  writer.Bit(parameters.frame_mbs_only ? 1 : 0);
  if (!parameters.frame_mbs_only) {
    writer.Bit(0);
  }
  writer.Bit(1);
  writer.Bit(parameters.Cropping() ? 1 : 0);
  if (parameters.Cropping()) {
    writer.Ue(parameters.crop_left);
    writer.Ue(parameters.crop_right);
    writer.Ue(parameters.crop_top);
    writer.Ue(parameters.crop_bottom);
  }
  writer.Bit(0);
  writer.Bit(1);
  return writer.Bytes();
}

inline std::string SpsNal(const SpsParameters& parameters) {
  std::string nal(R"(g)", 1);
  nal += SpsRbsp(parameters);
  return nal;
}

inline std::string SpsAnnexB(const SpsParameters& parameters) {
  std::string nal(R"(g)", 1);
  nal += SpsEmulationPrevent(SpsRbsp(parameters));
  return std::string("\x00\x00\x00\x01", 4) + nal;
}

}
