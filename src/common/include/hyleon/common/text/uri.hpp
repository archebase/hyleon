#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/text/ascii_case.hpp"

namespace hyleon::common::text {
using namespace ::duckdb;

inline constexpr std::string_view kUriFileScheme = "file";
inline constexpr std::string_view kUriSchemeSeparator = "://";
inline constexpr std::string_view kUriHttpScheme = "http";
inline constexpr std::string_view kUriHttpsScheme = "https";

inline std::size_t UriSeparatorOffset(std::string_view text) {
  return text.find(kUriSchemeSeparator);
}

inline bool UriHasScheme(std::string_view text) {
  const auto separator = UriSeparatorOffset(text);
  return separator != std::string_view::npos && separator != 0;
}

inline std::string_view UriSchemeOf(std::string_view text) {
  const auto separator = UriSeparatorOffset(text);
  if (separator == std::string_view::npos || separator == 0) {
    return {};
  }
  return text.substr(0, separator);
}

inline bool IsUriFileSchemeText(std::string_view scheme) {
  return EqualFold(scheme, kUriFileScheme);
}

inline bool UriIsHttpScheme(std::string_view text) {
  const auto scheme = UriSchemeOf(text);
  return EqualFold(scheme, kUriHttpScheme) || EqualFold(scheme, kUriHttpsScheme);
}

inline bool UriIsFileScheme(std::string_view text) {
  return IsUriFileSchemeText(UriSchemeOf(text));
}

inline bool UriIsLocalFileScheme(std::string_view text) {
  return UriIsFileScheme(text) && text.size() > kUriFileScheme.size() + kUriSchemeSeparator.size();
}

inline bool UriIsRemoteLocation(std::string_view text) {
  const auto scheme = UriSchemeOf(text);
  return !scheme.empty() && !IsUriFileSchemeText(scheme);
}

struct UriParts {
  std::string scheme;
  std::string authority;
  std::string remainder;
};

inline bool UriSplitPath(std::string_view text, UriParts& out) {
  out.scheme.clear();
  out.authority.clear();
  out.remainder.clear();
  const auto separator = text.find(kUriSchemeSeparator);
  if (separator == std::string_view::npos) {
    out.remainder = std::string(text);
    return true;
  }
  if (separator == 0) {
    return false;
  }
  out.scheme = std::string(text.substr(0, separator));
  const auto host = text.substr(separator + kUriSchemeSeparator.size());
  const auto host_end = host.find_first_of("/?#");
  out.authority = std::string(host.substr(0, host_end));
  if (host_end != std::string_view::npos) {
    out.remainder = std::string(host.substr(host_end));
  }
  return true;
}

inline bool UriSplit(std::string_view text, UriParts& out) {
  out.scheme.clear();
  out.authority.clear();
  out.remainder.clear();
  const auto separator = text.find(kUriSchemeSeparator);
  if (separator == std::string_view::npos) {
    if (!text.empty()) {
      out.authority = std::string(text);
    }
    return true;
  }
  if (separator == 0) {
    return false;
  }
  const auto scheme = text.substr(0, separator);
  out.scheme = std::string(scheme);
  const auto after_scheme = separator + kUriSchemeSeparator.size();
  if (IsUriFileSchemeText(scheme)) {
    out.remainder = std::string(text.substr(after_scheme));
    return true;
  }
  const auto host = text.substr(after_scheme);
  const auto host_end = host.find('/');
  out.authority = std::string(host.substr(0, host_end));
  if (host_end != std::string_view::npos) {
    out.remainder = std::string(host.substr(host_end));
  }
  return true;
}

inline std::string HttpEndpointRefusalMessage(std::string_view option_name, std::string_view text) {
  return std::string(option_name) + " '" + std::string(text) +
         "' must start with http:// or https://";
}

[[noreturn]] inline void ThrowHttpEndpointRefusal(std::string_view option_name,
                                                  std::string_view text) {
  throw duckdb::Exception(duckdb::ExceptionType::INVALID_INPUT,
                          HttpEndpointRefusalMessage(option_name, text));
}

inline bool UriSplitHttpEndpoint(std::string_view text, UriParts& out) {
  return UriIsHttpScheme(text) && UriSplit(text, out);
}

inline UriParts UriHttpEndpoint(std::string_view option_name, std::string_view text) {
  UriParts parts;
  if (!UriSplitHttpEndpoint(text, parts)) {
    ThrowHttpEndpointRefusal(option_name, text);
  }
  return parts;
}

inline std::string UriOrigin(const UriParts& parts) {
  if (parts.scheme.empty()) {
    return {};
  }
  return parts.scheme + std::string(kUriSchemeSeparator) + parts.authority;
}

inline std::string_view UriWithoutFileScheme(std::string_view text) {
  return text.substr(kUriFileScheme.size() + kUriSchemeSeparator.size());
}

}
