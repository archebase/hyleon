#include "hyleon_server/startup.hpp"

#include <exception>
#include <filesystem>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "metadata/metadata_store.hpp"

namespace {

namespace metadata = hyleon::metadata;

metadata::CatalogInfo MakeCatalog(std::string name) {
  metadata::CatalogInfo catalog;
  catalog.name = std::move(name);
  catalog.location = "/lake/" + catalog.name;
  return catalog;
}

std::string ScratchMetadataPath(const std::string& name) {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-startup-test";
  std::filesystem::create_directories(directory);
  const auto path = directory / name;
  std::filesystem::remove(path);
  return path.string();
}

void ConfigureMetadata(duckdb::Connection& connection, const std::string& path) {
  REQUIRE((!connection.Query("SET GLOBAL hyleon_metadata_backend = 'duckdb'")->HasError()));
  REQUIRE((!connection.Query("SET GLOBAL hyleon_metadata_path = '" + path + "'")->HasError()));
}

void RequireRegisteredCatalogRead() {
  const auto registry = hyleon::server::ReadCatalogRegistry(
      [] { return std::vector<metadata::CatalogInfo>{MakeCatalog("lake")}; });

  REQUIRE(registry.ok);
  REQUIRE(registry.error.empty());
  REQUIRE((registry.catalogs.size() == 1));
  REQUIRE((registry.catalogs.front().name == "lake"));
  REQUIRE((registry.catalogs.front().location == "/lake/lake"));
}

void RequireFailedCatalogRead() {
  const auto registry =
      hyleon::server::ReadCatalogRegistry([]() -> std::vector<metadata::CatalogInfo> {
        throw metadata::MetadataError("the registry is unreachable");
      });

  REQUIRE(!registry.ok);
  REQUIRE((registry.error == "the registry is unreachable"));
  REQUIRE(registry.catalogs.empty());
}

}

TEST_CASE("the metadata table reader reports what the metadata store returns", "[server_startup]") {
  SECTION("the read returns the registered catalogs") {
    RequireRegisteredCatalogRead();
  }

  SECTION("the read failure keeps the error and no catalogs") {
    RequireFailedCatalogRead();
  }
}

TEST_CASE("a fatal metadata table read is not reported as a broken metadata store",
          "[server_startup]") {
  SECTION("a cancelled read stays a cancellation") {
    bool cancelled = false;
    try {
      const auto registry = hyleon::server::ReadCatalogRegistry(
          []() -> std::vector<metadata::CatalogInfo> { throw duckdb::InterruptException(); });
      REQUIRE(registry.ok);
    } catch (const duckdb::InterruptException&) {
      cancelled = true;
    } catch (const std::exception&) {
      cancelled = false;
    }
    REQUIRE(cancelled);
  }

  SECTION("an allocation failure stays an allocation failure") {
    bool exhausted = false;
    try {
      const auto registry = hyleon::server::ReadCatalogRegistry(
          []() -> std::vector<metadata::CatalogInfo> { throw std::bad_alloc(); });
      REQUIRE(registry.ok);
    } catch (const std::bad_alloc&) {
      exhausted = true;
    } catch (const std::exception&) {
      exhausted = false;
    }
    REQUIRE(exhausted);
  }
}

TEST_CASE("the function library restore reports its counts and its failure", "[server_startup]") {
  SECTION("a configured metadata store restores nothing and reports zero") {
    const auto path = ScratchMetadataPath("restore.duckdb");
    duckdb::DuckDB database(nullptr);
    duckdb::Connection connection(database);
    ConfigureMetadata(connection, path);

    const auto restore = hyleon::server::RestoreFunctionLibrary(connection);

    REQUIRE(restore.ok);
    REQUIRE(restore.error.empty());
    REQUIRE((restore.restored == 0));
    REQUIRE((restore.disabled == 0));
    REQUIRE((restore.changed == 0));
    REQUIRE((restore.skipped == 0));
  }

  SECTION("an unconfigured metadata store is a restore failure") {
    duckdb::DuckDB database(nullptr);
    duckdb::Connection connection(database);

    const auto restore = hyleon::server::RestoreFunctionLibrary(connection);

    REQUIRE(!restore.ok);
    REQUIRE((restore.error.find("metadata store is not configured") != std::string::npos));
  }
}

TEST_CASE("the session catalog follows the attach result", "[server_startup]") {
  SECTION("no default catalog configured stays empty") {
    const auto session = hyleon::server::SelectSessionCatalog("", {});

    REQUIRE(session.name.empty());
    REQUIRE(session.error.empty());
  }

  SECTION("an attached default catalog is served") {
    const auto session = hyleon::server::SelectSessionCatalog("lake", {MakeCatalog("lake")});

    REQUIRE((session.name == "lake"));
    REQUIRE(session.error.empty());
  }

  SECTION("a default catalog that did not attach is refused") {
    const auto session = hyleon::server::SelectSessionCatalog("lake", {MakeCatalog("other")});

    REQUIRE(session.name.empty());
    REQUIRE((session.error.find("lake") != std::string::npos));
  }
}
