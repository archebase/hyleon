#pragma once

#include "hyleon/common/detail/internal_catalog.hpp"
using namespace ::hyleon::common::detail;

namespace duckdb::hyleon::operators::lance {

inline constexpr const char* kLanceInternalSchemaName = ::hyleon::common::detail::kScanSchemaName;
inline constexpr const char* kLanceScanFunctionName = ::hyleon::common::detail::kScanFunctionName;

inline std::string LanceInternalCatalogName(DatabaseInstance& db) {
  return ::hyleon::common::detail::CatalogName(db);
}

}  // namespace duckdb
