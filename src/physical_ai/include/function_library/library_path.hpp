#pragma once

#include <array>
#include <string>

#include "duckdb.hpp"
#include "session_option.hpp"

namespace duckdb::function_library {

constexpr const char* HYLEON_FUNCTION_OPTION_DYNAMIC_LIBRARY_PATH = "hyleon_dynamic_library_path";
constexpr const char* HYLEON_FUNCTION_OPTION_DEFAULT_CATALOG = "hyleon_default_catalog";

inline const std::array<physical_ai::SessionOptionSpec, 2>& HYLEON_FUNCTION_OPTIONS() {
  static const std::array<physical_ai::SessionOptionSpec, 2> spec = {{
      {HYLEON_FUNCTION_OPTION_DYNAMIC_LIBRARY_PATH, LogicalTypeId::VARCHAR,
       "Where a bare shared library name is searched for", Value(""), 0,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_FUNCTION_OPTION_DEFAULT_CATALOG, LogicalTypeId::VARCHAR,
       "The catalog the shadow of a dropped function is written to", Value(""), 0,
       physical_ai::SESSION_OPTION_UNBOUNDED},
  }};
  ;
  return spec;
}

std::string DynamicLibraryPath(ClientContext& context);

std::string ResolveLibraryPath(ClientContext& context, const std::string& declared);

std::string DigestOfFile(ClientContext& context, const std::string& path);

}
