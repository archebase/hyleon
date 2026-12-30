#include <bit>
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"

#include "catch.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace duckdb::hyleon::storage::lance::catalog;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace {

using ::duckdb::hyleon::storage::lance::catalog::LanceCapabilitiesOf;
using ::duckdb::hyleon::storage::lance::catalog::LanceRegistryCatalog;
using ::hyleon::metadata::CatalogOwnership;
using ::hyleon::metadata::CatalogStorage;

::hyleon::metadata::MetadataStore* MarkerStore(int* marker) {
  return std::bit_cast<::hyleon::metadata::MetadataStore*>(marker);
}

LanceRegistryCatalog CatalogWith(CatalogStorage storage, CatalogOwnership ownership) {
  LanceRegistryCatalog catalog;
  catalog.name = "c";
  catalog.storage = storage;
  catalog.ownership = ownership;
  static int marker = 0;
  catalog.store = MarkerStore(&marker);
  return catalog;
}

TEST_CASE("local + managed owns its tables", "[catalog_capabilities]") {
  const auto capabilities =
      LanceCapabilitiesOf(CatalogWith(CatalogStorage::Local, CatalogOwnership::Managed));
  REQUIRE(capabilities.registry_backed);
  REQUIRE(capabilities.can_write);
  REQUIRE(capabilities.can_register);
  REQUIRE(capabilities.can_rename);
}

TEST_CASE("local + read-only is a read-only catalog", "[catalog_capabilities]") {
  const auto capabilities =
      LanceCapabilitiesOf(CatalogWith(CatalogStorage::Local, CatalogOwnership::ReadOnly));
  REQUIRE(!capabilities.registry_backed);
  REQUIRE(!capabilities.can_write);
  REQUIRE(!capabilities.can_register);
  REQUIRE(!capabilities.can_rename);
}

TEST_CASE("remote + read-write writes through the service", "[catalog_capabilities]") {
  const auto capabilities =
      LanceCapabilitiesOf(CatalogWith(CatalogStorage::Remote, CatalogOwnership::ReadWrite));
  REQUIRE(!capabilities.registry_backed);
  REQUIRE(capabilities.can_write);
  REQUIRE(!capabilities.can_register);
  REQUIRE(!capabilities.can_rename);
}

TEST_CASE("remote + read-only writes nothing", "[catalog_capabilities]") {
  const auto capabilities =
      LanceCapabilitiesOf(CatalogWith(CatalogStorage::Remote, CatalogOwnership::ReadOnly));
  REQUIRE(!capabilities.registry_backed);
  REQUIRE(!capabilities.can_write);
  REQUIRE(!capabilities.can_register);
  REQUIRE(!capabilities.can_rename);
}

}
