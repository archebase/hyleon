#pragma once

#include "common/detail/internal_catalog.hpp"

using namespace ::hyleon::common;

namespace hyleon::sql {

using namespace ::duckdb;

inline constexpr const char* kLanceInternalSchemaName = ::hyleon::common::kScanSchemaName;
inline constexpr const char* kLanceScanFunctionName = ::hyleon::common::kScanFunctionName;

inline std::string LanceInternalCatalogName(DatabaseInstance& db) {
  return ::hyleon::common::CatalogName(db);
}

}  // namespace hyleon::sql
