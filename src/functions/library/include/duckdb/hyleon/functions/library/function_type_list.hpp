#pragma once

#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/text/whitespace.hpp"
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::library {

inline std::string TrimTypeListEntry(const std::string& entry) {
  return ::hyleon::common::text::TrimSpaceCopy(entry);
}

inline std::vector<std::string> SplitTypeList(const std::string& types) {
  std::vector<std::string> entries;
  if (TrimTypeListEntry(types).empty()) {
    return entries;
  }
  size_t start = 0;
  int depth = 0;
  for (size_t position = 0; position <= types.size(); position++) {
    const bool at_end = position == types.size();
    if (!at_end) {
      const char c = types[position];
      if (c == '(' || c == '[') {
        depth++;
        continue;
      }
      if (c == ')' || c == ']') {
        depth--;
        if (depth < 0) {
          throw ParserException("unbalanced brackets in the type list '%s'", types);
        }
        continue;
      }
      if (c != ',' || depth != 0) {
        continue;
      }
    }
    auto entry = TrimTypeListEntry(types.substr(start, position - start));
    start = position + 1;
    if (entry.empty()) {
      throw ParserException("an empty entry in the type list '%s'", types);
    }
    entries.push_back(std::move(entry));
  }
  if (depth != 0) {
    throw ParserException("unbalanced brackets in the type list '%s'", types);
  }
  return entries;
}

}
