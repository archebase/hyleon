#pragma once

#include <functional>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "metadata/metadata_store.hpp"

namespace hyleon::server {

using CatalogReader = std::function<std::vector<metadata::CatalogInfo>()>;

struct CatalogRegistry {
  bool ok = true;
  std::string error;
  std::vector<metadata::CatalogInfo> catalogs;
};

struct FunctionRestore {
  bool ok = true;
  std::string error;
  duckdb::idx_t restored = 0;
  duckdb::idx_t disabled = 0;
  duckdb::idx_t changed = 0;
  duckdb::idx_t skipped = 0;
};

struct SessionCatalog {
  std::string name;
  std::string error;
};

[[nodiscard]] CatalogRegistry ReadCatalogRegistry(const CatalogReader& read);

[[nodiscard]] FunctionRestore RestoreFunctionLibrary(duckdb::Connection& connection);

[[nodiscard]] SessionCatalog SelectSessionCatalog(
    const std::string& default_catalog, const std::vector<metadata::CatalogInfo>& attached);

}
