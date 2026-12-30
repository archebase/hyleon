#pragma once

#include <optional>
#include <string_view>

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/whitespace.hpp"

namespace hyleon::common::text {

inline std::optional<bool> ParseBoolText(std::string_view text) {
  if (EqualFold(text, "true") || EqualFold(text, "on") || EqualFold(text, "yes") ||
      EqualFold(text, "t") || text == "1") {
    return true;
  }
  if (EqualFold(text, "false") || EqualFold(text, "off") || EqualFold(text, "no") ||
      EqualFold(text, "f") || text == "0") {
    return false;
  }
  return std::nullopt;
}

inline std::optional<bool> ParseBoolTextOption(std::string_view text) {
  return ParseBoolText(TrimSpace(text));
}

inline std::string_view BoolText(bool value) {
  return value ? "true" : "false";
}

}
