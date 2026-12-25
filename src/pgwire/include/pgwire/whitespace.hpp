#ifndef HYLEON_PGWIRE_WHITESPACE_HPP
#define HYLEON_PGWIRE_WHITESPACE_HPP

#include <cstddef>
#include <string>
#include <string_view>

namespace hyleon::pgwire {

inline bool IsAsciiSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

inline std::string_view TrimSpace(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && IsAsciiSpace(text[begin])) {
    begin++;
  }
  while (end > begin && IsAsciiSpace(text[end - 1])) {
    end--;
  }
  return text.substr(begin, end - begin);
}

inline std::size_t SkipSpace(std::string_view text, std::size_t position) {
  while (position < text.size() && IsAsciiSpace(text[position])) {
    position++;
  }
  return position;
}

inline std::size_t TrimmedEnd(std::string_view text, std::size_t end) {
  while (end > 0 && IsAsciiSpace(text[end - 1])) {
    end--;
  }
  return end;
}

inline std::string TrimSpaceCopy(std::string_view text) {
  return std::string(TrimSpace(text));
}

inline std::string_view TrimSpaceInPlace(std::string& text) {
  const std::string_view trimmed = TrimSpace(text);
  const auto begin = static_cast<std::size_t>(trimmed.data() - text.data());
  if (begin > 0 || trimmed.size() < text.size()) {
    text = text.substr(begin, trimmed.size());
  }
  return text;
}

inline std::string_view TrimTrailingSemicolonsView(std::string_view text) {
  std::string_view trimmed = TrimSpace(text);
  while (!trimmed.empty() && trimmed.back() == ';') {
    trimmed = TrimSpace(trimmed.substr(0, trimmed.size() - 1));
  }
  return trimmed;
}

inline std::string TrimTrailingSemicolons(std::string_view text) {
  return std::string(TrimTrailingSemicolonsView(text));
}

inline std::string_view TrimTrailingNewlines(std::string_view text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

}

#endif
