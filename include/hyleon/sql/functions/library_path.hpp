#pragma once

#include <array>
#include <string>

#include "duckdb.hpp"
#include "hyleon/extension/session_option.hpp"
namespace hyleon::extension {}
using namespace hyleon::extension;

namespace hyleon::sql {
using namespace ::duckdb;

constexpr const char* kHyleonFunctionOptionDynamicLibraryPath = "hyleon_dynamic_library_path";
constexpr const char* kHyleonFunctionOptionDefaultCatalog = "hyleon_default_catalog";

inline const std::array<hyleon::extension::SessionOptionSpec, 2>&
HYLEON_FUNCTION_OPTIONS() {
  static const std::array<hyleon::extension::SessionOptionSpec, 2> spec = {{
      {kHyleonFunctionOptionDynamicLibraryPath, LogicalTypeId::VARCHAR,
       "Where a bare shared library name is searched for", Value(""), 0,
       hyleon::extension::kSessionOptionUnbounded},
      {kHyleonFunctionOptionDefaultCatalog, LogicalTypeId::VARCHAR,
       "The catalog the shadow of a dropped function is written to", Value(""), 0,
       hyleon::extension::kSessionOptionUnbounded},
  }};
  ;
  return spec;
}

std::string DynamicLibraryPath(ClientContext& context);

std::string ResolveLibraryPath(ClientContext& context, const std::string& declared);

std::string DigestOfFile(ClientContext& context, const std::string& path);

}
