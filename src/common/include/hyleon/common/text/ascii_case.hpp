#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace hyleon::common::text {

inline bool IsAsciiUpper(char c) {
  return c >= 'A' && c <= 'Z';
}

inline bool IsAsciiLower(char c) {
  return c >= 'a' && c <= 'z';
}

inline bool IsAsciiLetter(char c) {
  return IsAsciiUpper(c) || IsAsciiLower(c);
}

inline char FoldAscii(char c) {
  return IsAsciiUpper(c) ? static_cast<char>(c - 'A' + 'a') : c;
}

inline char UnfoldAscii(char c) {
  return IsAsciiLower(c) ? static_cast<char>(c - 'a' + 'A') : c;
}

inline std::string FoldAscii(std::string_view text) {
  std::string folded(text);
  std::for_each(folded.begin(), folded.end(), [](char& c) { c = FoldAscii(c); });
  return folded;
}

inline std::string UnfoldAscii(std::string_view text) {
  std::string unfolded(text);
  std::for_each(unfolded.begin(), unfolded.end(), [](char& c) { c = UnfoldAscii(c); });
  return unfolded;
}

inline bool EqualFold(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (size_t i = 0; i < left.size(); i++) {
    if (FoldAscii(left[i]) != FoldAscii(right[i])) {
      return false;
    }
  }
  return true;
}

inline bool StartsWithFold(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); i++) {
    if (FoldAscii(text[i]) != FoldAscii(prefix[i])) {
      return false;
    }
  }
  return true;
}

inline bool ContainsFold(std::string_view text, std::string_view needle) {
  if (needle.empty() || needle.size() > text.size()) {
    return false;
  }
  return std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                     [](char left, char right) { return FoldAscii(left) == FoldAscii(right); }) !=
         text.end();
}

}
