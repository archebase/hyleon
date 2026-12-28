#pragma once

#include <cstdint>
#include <string>

#include "duckdb/main/database.hpp"

namespace duckdb {

inline constexpr const char* kLanceInternalSchemaName = "main";
inline constexpr const char* kLanceScanFunctionName = "__lance_scan";

inline std::string LanceInternalCatalogName(DatabaseInstance& db) {
  return "__hyleon_internal_" + std::to_string(reinterpret_cast<std::uintptr_t>(&db));
}

}  // namespace duckdb
