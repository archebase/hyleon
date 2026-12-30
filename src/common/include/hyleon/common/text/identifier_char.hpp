#pragma once

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/numeric_text.hpp"

namespace hyleon::common::text {

inline bool IsIdentifierStart(char c) {
  return IsAsciiLetter(c) || c == '_';
}

inline bool IsIdentifierChar(char c) {
  return IsAsciiLetter(c) || IsDecimalDigit(c) || c == '_' || c == '$';
}

inline bool IsIdentifierByte(char c) {
  return !IsIdentifierChar(c);
}

}
