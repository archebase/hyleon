#include "hyleon/server/startup.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/pgwire/scram.hpp"

using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;
using namespace ::hyleon::server;

namespace {

namespace metadata = ::hyleon::metadata;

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

std::string ScratchPasswordFile(const std::string& name, std::string_view content) {
  const auto path = ScratchMetadataPath(name);
  std::ofstream file(path, std::ios::binary);
  file << content;
  file.close();
  return path;
}

std::unique_ptr<metadata::MetadataStore> OpenMetadataStore(const std::string& name) {
  metadata::MetadataConfig config;
  config.backend = metadata::MetadataBackend::Duckdb;
  config.path = ScratchMetadataPath(name);
  auto store = metadata::CreateMetadataStore(config);
  store->Initialize();
  return store;
}

void ConfigureMetadata(duckdb::Connection& connection, const std::string& path) {
  REQUIRE((!connection.Query("SET GLOBAL hyleon_metadata_backend = 'duckdb'")->HasError()));
  REQUIRE((!connection.Query("SET GLOBAL hyleon_metadata_path = '" + path + "'")->HasError()));
}

void RequireRegisteredCatalogRead() {
  const auto registry = ::hyleon::server::ReadCatalogRegistry(
      [] { return std::vector<metadata::CatalogInfo>{MakeCatalog("lake")}; });

  REQUIRE(registry.ok);
  REQUIRE(registry.error.empty());
  REQUIRE((registry.catalogs.size() == 1));
  REQUIRE((registry.catalogs.front().name == "lake"));
  REQUIRE((registry.catalogs.front().location == "/lake/lake"));
}

void RequireFailedCatalogRead() {
  const auto registry =
      ::hyleon::server::ReadCatalogRegistry([]() -> std::vector<metadata::CatalogInfo> {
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
      const auto registry = ::hyleon::server::ReadCatalogRegistry(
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
      const auto registry = ::hyleon::server::ReadCatalogRegistry(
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

    const auto restore = ::hyleon::server::RestoreFunctionLibrary(connection);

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

    const auto restore = ::hyleon::server::RestoreFunctionLibrary(connection);

    REQUIRE(!restore.ok);
    REQUIRE((restore.error.find("metadata store is not configured") != std::string::npos));
  }
}

TEST_CASE("the session catalog follows the attach result", "[server_startup]") {
  SECTION("no default catalog configured stays empty") {
    const auto session = ::hyleon::server::SelectSessionCatalog("", {});

    REQUIRE(session.name.empty());
    REQUIRE(session.error.empty());
  }

  SECTION("an attached default catalog is served") {
    const auto session = ::hyleon::server::SelectSessionCatalog("lake", {MakeCatalog("lake")});

    REQUIRE((session.name == "lake"));
    REQUIRE(session.error.empty());
  }

  SECTION("a default catalog that did not attach is refused") {
    const auto session = ::hyleon::server::SelectSessionCatalog("lake", {MakeCatalog("other")});

    REQUIRE(session.name.empty());
    REQUIRE((session.error.find("lake") != std::string::npos));
  }
}

TEST_CASE("the bootstrap role follows the role table and the bootstrap inputs",
          "[server_startup]") {
  SECTION("a first start creates the superuser, its verifier and claims unowned objects") {
    auto store = OpenMetadataStore("bootstrap-first.duckdb");
    metadata::CatalogInfo catalog;
    REQUIRE((store->CreateCatalog("lake", "/lake", metadata::CatalogStorage::Local,
                                  metadata::CatalogOwnership::Managed, "", catalog,
                                  0) == metadata::WriteResult::Changed));
    ::hyleon::server::BootstrapInput input;
    input.role = "admin";
    input.password_file = ScratchPasswordFile("bootstrap-password.txt", "secret\n");
    input.require_password = true;
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE(outcome.ok);
    REQUIRE(outcome.created);
    REQUIRE((outcome.role_name == "admin"));
    REQUIRE((outcome.role_id > 0));
    metadata::RoleInfo role;
    REQUIRE(store->GetRole("admin", role));
    REQUIRE((role.id == outcome.role_id));
    REQUIRE(role.superuser);
    REQUIRE(role.can_login);
    REQUIRE(::hyleon::pgwire::VerifyScramPassword(role.password_verifier, "secret"));
    metadata::CatalogInfo claimed;
    REQUIRE(store->GetCatalog("lake", claimed));
    REQUIRE((claimed.owner_id == role.id));
  }

  SECTION("existing roles ignore bootstrap inputs and report the first superuser") {
    auto store = OpenMetadataStore("bootstrap-existing.duckdb");
    metadata::RoleInfo existing;
    existing.name = "first_admin";
    existing.superuser = true;
    existing.can_login = true;
    REQUIRE((store->CreateRole(existing) == metadata::WriteResult::Changed));
    ::hyleon::server::BootstrapInput input;
    input.role = "replacement";
    input.password_file = "/does/not/matter";
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE(outcome.ok);
    REQUIRE_FALSE(outcome.created);
    REQUIRE((outcome.role_name == "first_admin"));
    metadata::RoleInfo missing;
    REQUIRE_FALSE(store->GetRole("replacement", missing));
    REQUIRE((store->ListRoles().size() == 1));
  }

  SECTION("existing roles without a superuser leave the compatibility owner empty") {
    auto store = OpenMetadataStore("bootstrap-nonsuper.duckdb");
    metadata::RoleInfo analyst;
    analyst.name = "analyst";
    analyst.can_login = true;
    REQUIRE((store->CreateRole(analyst) == metadata::WriteResult::Changed));
    ::hyleon::server::BootstrapInput input;
    input.role = "replacement";
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE(outcome.ok);
    REQUIRE_FALSE(outcome.created);
    REQUIRE(outcome.role_name.empty());
  }

  SECTION("an empty role table without bootstrap input is refused") {
    auto store = OpenMetadataStore("bootstrap-missing.duckdb");
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, {});
    REQUIRE_FALSE(outcome.ok);
    REQUIRE((outcome.error.find("bootstrap_role") != std::string::npos));
  }

  SECTION("legacy user and password create the first superuser") {
    auto store = OpenMetadataStore("bootstrap-legacy.duckdb");
    ::hyleon::server::BootstrapInput input;
    input.legacy_user = "legacy_admin";
    input.legacy_password = "legacy-secret";
    input.require_password = true;
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE(outcome.ok);
    REQUIRE(outcome.created);
    REQUIRE((outcome.role_name == "legacy_admin"));
    metadata::RoleInfo role;
    REQUIRE(store->GetRole("legacy_admin", role));
    REQUIRE(role.superuser);
    REQUIRE(role.can_login);
    REQUIRE(::hyleon::pgwire::VerifyScramPassword(role.password_verifier, "legacy-secret"));
  }

  SECTION("the new bootstrap keys win over the legacy inputs") {
    auto store = OpenMetadataStore("bootstrap-priority.duckdb");
    ::hyleon::server::BootstrapInput input;
    input.role = "new_admin";
    input.password_file = ScratchPasswordFile("bootstrap-priority.txt", "new-secret\n");
    input.legacy_user = "old_admin";
    input.legacy_password = "old-secret";
    input.require_password = true;
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE(outcome.ok);
    REQUIRE((outcome.role_name == "new_admin"));
    metadata::RoleInfo role;
    REQUIRE(store->GetRole("new_admin", role));
    REQUIRE(::hyleon::pgwire::VerifyScramPassword(role.password_verifier, "new-secret"));
    REQUIRE_FALSE(::hyleon::pgwire::VerifyScramPassword(role.password_verifier, "old-secret"));
    metadata::RoleInfo old;
    REQUIRE_FALSE(store->GetRole("old_admin", old));
  }

  SECTION("scram needs a password source to create the first role") {
    auto store = OpenMetadataStore("bootstrap-scram-nopass.duckdb");
    ::hyleon::server::BootstrapInput input;
    input.role = "admin";
    input.require_password = true;
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE_FALSE(outcome.ok);
    REQUIRE((outcome.error.find("bootstrap_password_file") != std::string::npos));
  }

  SECTION("trust may create the first role without a password") {
    auto store = OpenMetadataStore("bootstrap-trust-nopass.duckdb");
    ::hyleon::server::BootstrapInput input;
    input.role = "dev";
    input.require_password = false;
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE(outcome.ok);
    REQUIRE(outcome.created);
    metadata::RoleInfo role;
    REQUIRE(store->GetRole("dev", role));
    REQUIRE(role.superuser);
    REQUIRE(role.can_login);
    REQUIRE(role.password_verifier.empty());
  }

  SECTION("an unreadable password file is refused") {
    auto store = OpenMetadataStore("bootstrap-nofile.duckdb");
    ::hyleon::server::BootstrapInput input;
    input.role = "admin";
    input.password_file =
        (std::filesystem::temp_directory_path() / "hyleon-missing-password").string();
    input.require_password = true;
    const auto outcome = ::hyleon::server::BootstrapSuperuser(*store, input);
    REQUIRE_FALSE(outcome.ok);
    REQUIRE((outcome.error.find("bootstrap_password_file") != std::string::npos));
  }
}
