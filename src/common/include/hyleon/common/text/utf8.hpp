#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace hyleon::common::text {

inline constexpr uint32_t kMaxUtf8CodePoint = 0x10FFFFU;
inline constexpr uint32_t kUtf8ContinuationMask = 0xC0U;
inline constexpr uint32_t kUtf8ContinuationPrefix = 0x80U;
inline constexpr uint32_t kUtf8PayloadMask = 0x3FU;

enum class Utf8Status : uint8_t {
  Ok,
  MalformedLead,
  Truncated,
};

struct Utf8CodePoint {
  uint32_t code_point = 0;
  size_t length = 1;
};

inline bool AppendUtf8CodePoint(uint32_t code_point, std::string& out) {
  if (code_point <= 0x7F) {
    out.push_back(static_cast<char>(code_point));
    return true;
  }
  if (code_point <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
    out.push_back(static_cast<char>(kUtf8ContinuationPrefix | (code_point & kUtf8PayloadMask)));
    return true;
  }
  if (code_point <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
    out.push_back(
        static_cast<char>(kUtf8ContinuationPrefix | ((code_point >> 6U) & kUtf8PayloadMask)));
    out.push_back(static_cast<char>(kUtf8ContinuationPrefix | (code_point & kUtf8PayloadMask)));
    return true;
  }
  if (code_point <= kMaxUtf8CodePoint) {
    out.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
    out.push_back(
        static_cast<char>(kUtf8ContinuationPrefix | ((code_point >> 12U) & kUtf8PayloadMask)));
    out.push_back(
        static_cast<char>(kUtf8ContinuationPrefix | ((code_point >> 6U) & kUtf8PayloadMask)));
    out.push_back(static_cast<char>(kUtf8ContinuationPrefix | (code_point & kUtf8PayloadMask)));
    return true;
  }
  return false;
}

inline Utf8Status ReadUtf8CodePoint(std::string_view text, size_t& offset, Utf8CodePoint& decoded) {
  const auto lead = static_cast<uint32_t>(static_cast<uint8_t>(text[offset]));
  if (lead < 0x80U) {
    decoded = {lead, 1};
    offset += 1;
    return Utf8Status::Ok;
  }
  uint32_t code_point = 0;
  size_t length = 1;
  if ((lead & 0xE0U) == 0xC0U) {
    code_point = lead & 0x1FU;
    length = 2;
  } else if ((lead & 0xF0U) == 0xE0U) {
    code_point = lead & 0x0FU;
    length = 3;
  } else if ((lead & 0xF8U) == 0xF0U) {
    code_point = lead & 0x07U;
    length = 4;
  } else {
    return Utf8Status::MalformedLead;
  }
  if (offset + length > text.size()) {
    return Utf8Status::Truncated;
  }
  for (size_t step = 1; step < length; step++) {
    code_point =
        (code_point << 6U) |
        (static_cast<uint32_t>(static_cast<uint8_t>(text[offset + step])) & kUtf8PayloadMask);
  }
  decoded = {code_point, length};
  offset += length;
  return Utf8Status::Ok;
}

}
