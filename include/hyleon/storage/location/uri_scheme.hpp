#pragma once

#include <string_view>

#include "duckdb/common/string.hpp"
#include "hyleon/common/text/uri.hpp"

namespace hyleon::storage {

inline bool LanceUriHasS3Scheme(std::string_view location) {
  return ::hyleon::common::UriSchemeOf(location) == "s3";
}

inline bool LanceUriHasHttpScheme(std::string_view location) {
  return ::hyleon::common::UriIsHttpScheme(location);
}

}
