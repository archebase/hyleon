#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::common::text {

inline constexpr std::string_view kBase64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

inline std::string Base64Encode(std::string_view bytes) {
  std::string out;
  out.reserve(4 * ((bytes.size() + 2) / 3));
  size_t index = 0;
  const auto byte_at = [&](size_t position) {
    return static_cast<unsigned int>(static_cast<unsigned char>(bytes[position]));
  };
  while (index + 3 <= bytes.size()) {
    const auto combined = (byte_at(index) << 16U) | (byte_at(index + 1) << 8U) | byte_at(index + 2);
    out.push_back(kBase64Alphabet[(combined >> 18U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(combined >> 12U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(combined >> 6U) & 0x3FU]);
    out.push_back(kBase64Alphabet[combined & 0x3FU]);
    index += 3;
  }
  const size_t remaining = bytes.size() - index;
  if (remaining == 0) {
    return out;
  }
  const auto combined = (byte_at(index) << 16U) | (remaining > 1 ? byte_at(index + 1) << 8U : 0U);
  out.push_back(kBase64Alphabet[(combined >> 18U) & 0x3FU]);
  out.push_back(kBase64Alphabet[(combined >> 12U) & 0x3FU]);
  out.push_back(remaining > 1 ? kBase64Alphabet[(combined >> 6U) & 0x3FU] : '=');
  out.push_back('=');
  return out;
}

inline std::string Base64Encode(const std::vector<uint8_t>& bytes) {
  return Base64Encode(std::string_view(std::bit_cast<const char*>(bytes.data()), bytes.size()));
}

inline bool Base64Decode(std::string_view text, std::string& out) {
  size_t padding = 0;
  while (!text.empty() && text.size() > padding && text[text.size() - 1 - padding] == '=') {
    padding++;
  }
  if (padding > 2) {
    return false;
  }
  text.remove_suffix(padding);
  const auto value = [](char character) -> unsigned int {
    return static_cast<unsigned int>(kBase64Alphabet.find(character));
  };
  std::string decoded;
  decoded.reserve(3 * (text.size() / 4) + 2);
  unsigned int buffer = 0;
  int bits = 0;
  for (const char character : text) {
    const unsigned int digit = value(character);
    if (digit >= 64U) {
      return false;
    }
    buffer = (buffer << 6U) | digit;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      decoded.push_back(static_cast<char>((buffer >> static_cast<unsigned int>(bits)) & 0xFFU));
    }
  }
  if ((padding == 0 && text.size() % 4 == 1) || (padding == 1 && text.size() % 4 != 3) ||
      (padding == 2 && text.size() % 4 != 2)) {
    return false;
  }
  out = std::move(decoded);
  return true;
}

}
