#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace hyleon::common::text {

inline constexpr std::string_view kHexDigits = "0123456789abcdef";
inline constexpr std::string_view kByteaHexPrefix = "\\x";

inline int HexDigitValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

inline bool IsHexDigit(char c) {
  return HexDigitValue(c) >= 0;
}

inline char HexDigitChar(uint8_t nibble) {
  return kHexDigits.at(static_cast<size_t>(nibble & 0x0FU));
}

inline void AppendHexByte(std::string& out, uint8_t byte) {
  out.push_back(HexDigitChar(static_cast<uint8_t>(byte >> 4U)));
  out.push_back(HexDigitChar(static_cast<uint8_t>(byte & 0x0FU)));
}

inline void AppendHexEscapedByte(std::string& out, uint8_t byte) {
  out.append(kByteaHexPrefix);
  AppendHexByte(out, byte);
}

inline void AppendByteaHex(std::string& out, std::string_view bytes) {
  out.append(kByteaHexPrefix);
  out.reserve(out.size() + bytes.size() * 2);
  for (const char byte : bytes) {
    AppendHexByte(out, static_cast<uint8_t>(byte));
  }
}

inline std::string ByteaHex(std::string_view bytes) {
  std::string text;
  text.reserve(kByteaHexPrefix.size() + bytes.size() * 2);
  AppendByteaHex(text, bytes);
  return text;
}

inline bool DecodeHex(std::string_view digits, std::string& out) {
  if (digits.size() % 2 != 0) {
    return false;
  }
  out.reserve(out.size() + digits.size() / 2);
  for (size_t i = 0; i < digits.size(); i += 2) {
    const int high = HexDigitValue(digits[i]);
    const int low = HexDigitValue(digits[i + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    out.push_back(static_cast<char>((static_cast<unsigned int>(high) << 4U) |
                                    static_cast<unsigned int>(low)));
  }
  return true;
}

}
