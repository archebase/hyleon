#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "hyleon/pgwire/binary.hpp"

namespace hyleon::pgwire::detail {

inline constexpr int kMaxNumericIntegerDigits = 1000;
inline constexpr int kMaxNumericScale = 1000;
inline constexpr uint16_t kMaxNumericDigitGroup = 9999;
inline constexpr int32_t kMaxArrayDimensions = 6;
inline constexpr int64_t kMaxTimeMicros = 86399999999LL;

BinaryValueStatus CheckNumericSign(uint16_t sign);
BinaryValueStatus CheckTimeMicros(int64_t micros);
BinaryValueStatus CheckArrayDimensions(int64_t dimensions);
BinaryValueStatus CheckArrayDepth(int64_t depth);
BinaryValueStatus DecodeNumeric(std::string_view payload, std::string& text);
BinaryValueStatus AppendNumeric(std::string& out, std::string_view value);
bool UuidBytes(std::string_view text, std::string& bytes);

}
