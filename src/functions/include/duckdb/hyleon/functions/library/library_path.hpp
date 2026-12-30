#pragma once

#include <array>
#include <string>

#include "duckdb.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;

namespace duckdb::hyleon::functions::library {

constexpr const char* kHyleonFunctionOptionDynamicLibraryPath = "hyleon_dynamic_library_path";
constexpr const char* kHyleonFunctionOptionDefaultCatalog = "hyleon_default_catalog";

inline const std::array<duckdb::hyleon::extension::SessionOptionSpec, 2>&
HYLEON_FUNCTION_OPTIONS() {
  static const std::array<duckdb::hyleon::extension::SessionOptionSpec, 2> spec = {{
      {kHyleonFunctionOptionDynamicLibraryPath, LogicalTypeId::VARCHAR,
       "Where a bare shared library name is searched for", Value(""), 0,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonFunctionOptionDefaultCatalog, LogicalTypeId::VARCHAR,
       "The catalog the shadow of a dropped function is written to", Value(""), 0,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
  }};
  ;
  return spec;
}

std::string DynamicLibraryPath(ClientContext& context);

std::string ResolveLibraryPath(ClientContext& context, const std::string& declared);

std::string DigestOfFile(ClientContext& context, const std::string& path);

}
