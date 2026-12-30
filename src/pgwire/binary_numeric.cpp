#include "hyleon/pgwire/binary.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "../detail/binary_numeric.hpp"
#include "hyleon/common/text/hex.hpp"

namespace hyleon::pgwire::detail {

using namespace ::hyleon::common::text;

constexpr uint16_t kNumericSignPositive = 0x0000;
constexpr uint16_t kNumericSignNegative = 0x4000;
constexpr uint16_t kNumericSignNan = 0xC000;
constexpr uint16_t kNumericSignPositiveInfinity = 0xD000;
constexpr uint16_t kNumericSignNegativeInfinity = 0xF000;

BinaryValueStatus CheckNumericSign(uint16_t sign) {
  switch (sign) {
    case kNumericSignPositive:
    case kNumericSignNegative:
    case kNumericSignNan:
      return BinaryValueStatus::Ok;
    case kNumericSignPositiveInfinity:
    case kNumericSignNegativeInfinity:
      return BinaryValueStatus::ValueOutOfRange;
    default:
      return BinaryValueStatus::InvalidSign;
  }
}

BinaryValueStatus CheckTimeMicros(int64_t micros) {
  return micros < 0 || micros > kMaxTimeMicros ? BinaryValueStatus::ValueOutOfRange
                                               : BinaryValueStatus::Ok;
}

BinaryValueStatus CheckArrayDimensions(int64_t dimensions) {
  return dimensions < 0 || dimensions > kMaxArrayDimensions ? BinaryValueStatus::TooDeep
                                                            : BinaryValueStatus::Ok;
}

BinaryValueStatus CheckArrayDepth(int64_t depth) {
  return depth < 1 ? BinaryValueStatus::Malformed : CheckArrayDimensions(depth);
}

void AppendGroup(std::string& out, int value) {
  out.push_back(static_cast<char>('0' + (value / 1000) % 10));
  out.push_back(static_cast<char>('0' + (value / 100) % 10));
  out.push_back(static_cast<char>('0' + (value / 10) % 10));
  out.push_back(static_cast<char>('0' + value % 10));
}

bool FitsUInt16(size_t value) {
  return value <= static_cast<size_t>(std::numeric_limits<uint16_t>::max());
}

BinaryValueStatus DecodeNumeric(std::string_view payload, std::string& text) {
  if (payload.size() < 8) {
    return BinaryValueStatus::Truncated;
  }
  const auto digit_count = static_cast<int16_t>(ReadBigEndianUInt16(payload, 0));
  const auto weight = static_cast<int16_t>(ReadBigEndianUInt16(payload, 2));
  const uint16_t sign = ReadBigEndianUInt16(payload, 4);
  const uint16_t scale = ReadBigEndianUInt16(payload, 6);
  if (digit_count < 0 ||
      payload.size() != static_cast<size_t>(8) + static_cast<size_t>(digit_count) * 2) {
    return BinaryValueStatus::Malformed;
  }
  const auto sign_status = CheckNumericSign(sign);
  if (sign_status != BinaryValueStatus::Ok) {
    return sign_status;
  }
  if (sign == kNumericSignNan) {
    text = "NaN";
    return BinaryValueStatus::Ok;
  }
  const int integer_digits = weight >= 0 ? (static_cast<int>(weight) + 1) * 4 : 0;
  if (integer_digits > kMaxNumericIntegerDigits || scale > kMaxNumericScale) {
    return BinaryValueStatus::Malformed;
  }
  for (int index = 0; index < static_cast<int>(digit_count); index++) {
    const uint16_t group = ReadBigEndianUInt16(payload, 8 + static_cast<size_t>(index) * 2);
    if (group > kMaxNumericDigitGroup) {
      return BinaryValueStatus::Malformed;
    }
  }
  const auto digit = [&](int exponent) {
    const int index = static_cast<int>(weight) - exponent;
    if (index < 0 || index >= static_cast<int>(digit_count)) {
      return 0;
    }
    return static_cast<int>(ReadBigEndianUInt16(payload, 8 + static_cast<size_t>(index) * 2));
  };
  std::string rendered;
  rendered.reserve(static_cast<size_t>(integer_digits) + static_cast<size_t>(scale) + 2);
  const int integer_groups = weight >= 0 ? static_cast<int>(weight) + 1 : 0;
  for (int group = 0; group < integer_groups; group++) {
    const int value = digit(static_cast<int>(weight) - group);
    if (group == 0) {
      rendered += std::to_string(value);
    } else {
      AppendGroup(rendered, value);
    }
  }
  if (rendered.empty()) {
    rendered = '0';
  }
  if (scale > 0) {
    const int groups = (static_cast<int>(scale) + 3) / 4;
    rendered.push_back('.');
    for (int group = 1; group <= groups; group++) {
      AppendGroup(rendered, digit(-group));
    }
    rendered.resize(rendered.size() - static_cast<size_t>(groups * 4 - scale));
  }
  const bool negative = sign == 0x4000 && rendered.find_first_not_of("0.") != std::string::npos;
  text = negative ? "-" + rendered : rendered;
  return BinaryValueStatus::Ok;
}

BinaryValueStatus AppendNumeric(std::string& out, std::string_view value) {
  if (value == "NaN") {
    AppendBigEndian16(out, 0);
    AppendBigEndian16(out, 0);
    AppendBigEndian16(out, kNumericSignNan);
    AppendBigEndian16(out, 0);
    return BinaryValueStatus::Ok;
  }
  const bool negative = !value.empty() && value.front() == '-';
  if (negative) {
    value.remove_prefix(1);
  }
  const size_t point = value.find('.');
  const std::string_view whole = point == std::string_view::npos ? value : value.substr(0, point);
  const std::string_view fraction =
      point == std::string_view::npos ? std::string_view() : value.substr(point + 1);
  if (fraction.size() > static_cast<size_t>(kMaxNumericScale)) {
    return BinaryValueStatus::Malformed;
  }

  const size_t whole_groups = (whole.size() + 3) / 4;
  const size_t padded_whole = whole_groups * 4;
  std::vector<uint16_t> groups;
  for (size_t group = 0; group < whole_groups; group++) {
    uint16_t digits = 0;
    for (size_t i = group * 4; i < group * 4 + 4; i++) {
      const size_t index = i - (padded_whole - whole.size());
      const int digit = index < whole.size() ? whole[index] - '0' : 0;
      digits = static_cast<uint16_t>(digits * 10 + digit);
    }
    groups.push_back(digits);
  }
  const size_t fraction_groups = (fraction.size() + 3) / 4;
  for (size_t group = 0; group < fraction_groups; group++) {
    uint16_t digits = 0;
    for (size_t i = 0; i < 4; i++) {
      const size_t index = group * 4 + i;
      const int digit = index < fraction.size() ? fraction[index] - '0' : 0;
      digits = static_cast<uint16_t>(digits * 10 + digit);
    }
    groups.push_back(digits);
  }

  int weight = static_cast<int>(whole_groups) - 1;
  while (!groups.empty() && groups.front() == 0) {
    groups.erase(groups.begin());
    weight--;
  }
  while (!groups.empty() && groups.back() == 0) {
    groups.pop_back();
  }
  const int integer_digits = weight >= 0 ? (weight + 1) * 4 : 0;
  if (integer_digits > kMaxNumericIntegerDigits) {
    return BinaryValueStatus::Malformed;
  }
  if (!FitsUInt16(groups.size()) || !FitsUInt16(fraction.size()) ||
      weight < std::numeric_limits<int16_t>::min() ||
      weight > std::numeric_limits<int16_t>::max()) {
    return BinaryValueStatus::Malformed;
  }
  if (groups.empty()) {
    AppendBigEndian16(out, 0);
    AppendBigEndian16(out, 0);
    AppendBigEndian16(out, 0);
    AppendBigEndian16(out, static_cast<uint16_t>(fraction.size()));
    return BinaryValueStatus::Ok;
  }
  AppendBigEndian16(out, static_cast<uint16_t>(groups.size()));
  AppendBigEndian16(out, static_cast<uint16_t>(weight));
  AppendBigEndian16(out, negative ? kNumericSignNegative : kNumericSignPositive);
  AppendBigEndian16(out, static_cast<uint16_t>(fraction.size()));
  for (const uint16_t digits : groups) {
    AppendBigEndian16(out, digits);
  }
  return BinaryValueStatus::Ok;
}

bool UuidBytes(std::string_view text, std::string& bytes) {
  std::string digits;
  digits.reserve(text.size());
  for (const char c : text) {
    if (c != '-') {
      digits.push_back(c);
    }
  }
  bytes.clear();
  if (!DecodeHex(digits, bytes) || bytes.size() != 16) {
    bytes.clear();
    return false;
  }
  return true;
}

}
