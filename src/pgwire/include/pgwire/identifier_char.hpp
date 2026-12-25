#pragma once

#include "pgwire/ascii_case.hpp"
#include "pgwire/numeric_text.hpp"

namespace hyleon::pgwire {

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
