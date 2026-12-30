#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "hyleon/common/text/string_util.hpp"
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::sql {

inline bool LanceLocationIsDatasetAtDepth(const string& relative, size_t max_segments) {
  if (relative.empty()) {
    return false;
  }
  auto segments = StringUtil::Split(relative, '/');
  if (segments.size() > max_segments) {
    return false;
  }
  return IsLanceDatasetDirectoryName(segments.back());
}

inline bool IsLocationSeparator(char c) {
  return c == '/' || c == '\\';
}

inline bool LanceLocationStripsRoot(const string& root, const string& location, string& relative) {
  relative.clear();
  if (root.empty() || location.empty()) {
    return false;
  }
  const auto normalized_root = ::hyleon::common::text::TrimTrailingSlashes(root);
  const auto normalized_location = ::hyleon::common::text::TrimTrailingSlashes(location);
  if (!StringUtil::StartsWith(normalized_location, normalized_root)) {
    return false;
  }
  const bool root_is_separator =
      normalized_root.size() == 1 && IsLocationSeparator(normalized_root[0]);
  const auto remainder = normalized_location.substr(normalized_root.size());
  if (!root_is_separator && (remainder.empty() || !IsLocationSeparator(remainder[0]))) {
    return false;
  }
  const auto first = remainder.find_first_not_of("/\\");
  relative = first == string::npos ? string() : remainder.substr(first);
  return !relative.empty();
}

}
