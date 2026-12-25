#include "hyleon_server/startup.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <vector>

#include "metadata/metadata_store.hpp"
#include "pgwire/errors.hpp"

namespace hyleon::server {
namespace {

[[nodiscard]] FunctionRestore ReadFunctionRestore(duckdb::QueryResult& result) {
  FunctionRestore restore;
  if (result.HasError()) {
    restore.ok = false;
    restore.error = hyleon::pgwire::DescribeFailure(result.GetErrorObject()).message;
    return restore;
  }
  const auto chunk = result.Fetch();
  if (!chunk || chunk->size() == 0) {
    restore.ok = false;
    restore.error = "the function library restore query returned no row";
    return restore;
  }
  const auto count = [&](duckdb::idx_t column) {
    return static_cast<duckdb::idx_t>(chunk->GetValue(column, 0).GetValue<int64_t>());
  };
  restore.restored = count(0);
  restore.disabled = count(1);
  restore.changed = count(2);
  restore.skipped = count(3);
  return restore;
}

}

CatalogRegistry ReadCatalogRegistry(const CatalogReader& read) {
  CatalogRegistry registry;
  try {
    registry.catalogs = read();
  } catch (...) {
    const std::exception_ptr thrown = std::current_exception();
    if (hyleon::pgwire::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    registry.ok = false;
    registry.error =
        hyleon::pgwire::DescribeCaughtException("metadata tables could not be read").message;
  }
  return registry;
}

FunctionRestore RestoreFunctionLibrary(duckdb::Connection& connection) {
  auto result = connection.Query(
      "SELECT restored, disabled, changed, skipped FROM __hyleon_restore_functions()");
  if (!result) {
    FunctionRestore restore;
    restore.ok = false;
    restore.error = hyleon::pgwire::DescribeFailure(result.get()).message;
    return restore;
  }
  return ReadFunctionRestore(*result);
}

SessionCatalog SelectSessionCatalog(const std::string& default_catalog,
                                    const std::vector<metadata::CatalogInfo>& attached) {
  SessionCatalog session;
  if (default_catalog.empty()) {
    return session;
  }
  const bool attached_default = std::any_of(
      attached.begin(), attached.end(),
      [&](const metadata::CatalogInfo& catalog) { return catalog.name == default_catalog; });
  if (attached_default) {
    session.name = default_catalog;
    return session;
  }
  session.error = default_catalog +
                  " is the configured default catalog but the server did not attach it; sessions "
                  "start without a default catalog";
  return session;
}

}
