#pragma once

#include "pgwire/internal_catalog.hpp"

namespace duckdb {

inline constexpr const char* kLanceInternalSchemaName = hyleon::internal::kScanSchemaName;
inline constexpr const char* kLanceScanFunctionName = hyleon::internal::kScanFunctionName;

inline std::string LanceInternalCatalogName(DatabaseInstance& db) {
  return hyleon::internal::CatalogName(db);
}

}  // namespace duckdb
