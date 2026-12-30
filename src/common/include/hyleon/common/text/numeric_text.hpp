#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace hyleon::common::text {

inline bool IsDecimalDigit(char c) {
  return c >= '0' && c <= '9';
}

inline bool IsDecimalDigits(std::string_view text) {
  return std::ranges::all_of(text, IsDecimalDigit);
}

inline bool IsDecimalIntegerText(std::string_view text) {
  return !text.empty() && IsDecimalDigits(text);
}

template <typename T>
inline constexpr bool kDecimalIntegerTarget =
    std::is_same_v<T, int8_t> || std::is_same_v<T, int16_t> || std::is_same_v<T, int32_t> ||
    std::is_same_v<T, int64_t> || std::is_same_v<T, uint32_t> || std::is_same_v<T, uint64_t>;

template <typename T>
bool ParseDecimalInteger(std::string_view text, T& out) {
  static_assert(kDecimalIntegerTarget<T>,
                "ParseDecimalInteger reads into int8_t, int16_t, int32_t, int64_t, uint32_t or "
                "uint64_t");
  if (text.empty()) {
    return false;
  }
  if constexpr (std::is_signed_v<T>) {
    if (text.front() == '+') {
      text.remove_prefix(1);
      if (text.empty()) {
        return false;
      }
    }
  }
  T parsed = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size()) {
    return false;
  }
  out = parsed;
  return true;
}

template <typename T>
bool ParseDecimalReal(std::string_view text, T& out) {
  static_assert(std::is_same_v<T, double> || std::is_same_v<T, float>,
                "ParseDecimalReal reads into double or float");
  if (text.empty()) {
    return false;
  }
  T parsed = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size()) {
    return false;
  }
  out = parsed;
  return true;
}

}
