#pragma once

#include <string>
#include <utility>
#include <vector>

namespace hyleon::common {

inline std::vector<std::string> SplitQualifiedName(const std::string& text) {
  std::vector<std::string> parts;
  std::string current;
  for (const char character : text) {
    if (character == '.') {
      parts.push_back(std::move(current));
      current.clear();
    } else {
      current.push_back(character);
    }
  }
  parts.push_back(std::move(current));
  return parts;
}

}
