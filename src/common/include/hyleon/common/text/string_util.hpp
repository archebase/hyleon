#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "duckdb/common/string.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/whitespace.hpp"

namespace hyleon::common::text {
using namespace ::duckdb;

using ::hyleon::common::text::TrimSpaceCopy;

inline constexpr size_t kTextPreviewBytes = 240;

inline constexpr size_t kLanceSnapshotVersionWidth = 12;

inline string LanceSnapshotId(int64_t dataset_version) {
  string digits = std::to_string(dataset_version);
  if (digits.size() < kLanceSnapshotVersionWidth) {
    digits.insert(0, kLanceSnapshotVersionWidth - digits.size(), '0');
  }
  return "lance-version:" + digits;
}

inline string TruncateWithEllipsis(const string& value, size_t max_bytes) {
  if (max_bytes == 0 || value.size() <= max_bytes) {
    return value;
  }
  return value.substr(0, max_bytes) + "...";
}

inline string BoundedTextPreview(const string& text) {
  return TruncateWithEllipsis(TrimSpaceCopy(text), kTextPreviewBytes);
}

inline string TrimTrailingSlashes(string value) {
  while (value.size() > 1 && (value.back() == '/' || value.back() == '\\')) {
    value.pop_back();
  }
  return value;
}

inline string PathBasename(const string& path) {
  const auto separator = path.find_last_of("/\\");
  return separator == string::npos ? path : path.substr(separator + 1);
}

inline string JoinUrlPath(const string& root, const string& child) {
  if (root.empty()) {
    return child;
  }
  if (child.empty()) {
    return root;
  }
  const string trimmed = TrimTrailingSlashes(root);
  return trimmed == "/" ? trimmed + child : trimmed + "/" + child;
}

}
