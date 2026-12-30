#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "hyleon/common/text/numeric_text.hpp"
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::catalog::detail {

inline std::optional<uint64_t> TransactionReadVersion(std::string_view entry_name) {
  const auto separator = entry_name.find('-');
  if (separator == std::string_view::npos || separator == 0) {
    return std::nullopt;
  }
  const auto prefix = entry_name.substr(0, separator);
  uint64_t version = 0;
  if (!ParseDecimalInteger(prefix, version)) {
    return std::nullopt;
  }
  return version;
}

inline std::optional<uint64_t> DatasetVersionNumber(std::string_view text) {
  const auto separator = text.rfind(':');
  if (separator == std::string_view::npos) {
    return std::nullopt;
  }
  uint64_t version = 0;
  if (!ParseDecimalInteger(text.substr(separator + 1), version)) {
    return std::nullopt;
  }
  return version;
}

inline bool TransactionStillActive(uint64_t read_version, uint64_t dataset_version) {
  return dataset_version == 0 || read_version >= dataset_version - 1;
}

}
