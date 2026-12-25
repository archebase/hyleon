#pragma once

#include <string_view>

#include "duckdb/common/string.hpp"
#include "pgwire/uri.hpp"

namespace duckdb {

inline bool LanceUriHasS3Scheme(std::string_view location) {
  return hyleon::pgwire::UriSchemeOf(location) == "s3";
}

inline bool LanceUriHasHttpScheme(std::string_view location) {
  return hyleon::pgwire::UriIsHttpScheme(location);
}

}
