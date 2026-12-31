#pragma once

#include "duckdb/common/path.hpp"
#include "duckdb/common/string.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

inline string JoinStoragePath(const string& root, const string& child) {
  if (root.empty()) {
    return child;
  }
  if (child.empty()) {
    return root;
  }
  return Path::FromString(root).Join(child).ToString();
}

}
