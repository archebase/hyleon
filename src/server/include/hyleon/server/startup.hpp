#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "hyleon/metadata/metadata_store.hpp"
using namespace ::hyleon::metadata;

namespace hyleon::server {

using CatalogReader = std::function<std::vector<metadata::CatalogInfo>()>;

struct BootstrapInput {
  std::string role;
  std::string password_file;
  std::string legacy_user;
  std::string legacy_password;
  bool require_password = false;
};

struct BootstrapOutcome {
  bool ok = true;
  bool created = false;
  std::string error;
  int64_t role_id = 0;
  std::string role_name;
};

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

[[nodiscard]] BootstrapOutcome BootstrapSuperuser(metadata::MetadataStore& store,
                                                  const BootstrapInput& input);

[[nodiscard]] FunctionRestore RestoreFunctionLibrary(duckdb::Connection& connection);

[[nodiscard]] SessionCatalog SelectSessionCatalog(
    const std::string& default_catalog, const std::vector<metadata::CatalogInfo>& attached);

}
