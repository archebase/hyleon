#pragma once

#include <string_view>

#include "duckdb/common/string.hpp"
#include "hyleon/common/text/uri.hpp"
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::sql {

inline bool LanceUriHasS3Scheme(std::string_view location) {
  return ::hyleon::common::text::UriSchemeOf(location) == "s3";
}

inline bool LanceUriHasHttpScheme(std::string_view location) {
  return ::hyleon::common::text::UriIsHttpScheme(location);
}

}
