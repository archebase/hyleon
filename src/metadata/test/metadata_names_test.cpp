
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "catch.hpp"
#include "duckdb/common/exception.hpp"
#include "metadata/metadata_store.hpp"

namespace {

using hyleon::metadata::AcceptableNames;
using hyleon::metadata::CatalogOwnership;
using hyleon::metadata::CatalogStorage;
using hyleon::metadata::MetadataBackend;
using hyleon::metadata::NameOf;
using hyleon::metadata::ParseCatalogOwnership;
using hyleon::metadata::ParseCatalogStorage;
using hyleon::metadata::ParseMetadataBackend;

constexpr std::array<std::string_view, 8> kIllegalNames = {
    "", " ", "locall", "remote ", "read--write", "managed-catalog", "postgre", "duckdb2"};

struct BackendCase {
  MetadataBackend value;
  std::string_view canonical;
  std::span<const std::string_view> aliases;
};

constexpr std::array<std::string_view, 0> kNoBackendAliases{};
constexpr std::array<std::string_view, 2> kPostgresAliases{"postgresql", "pg"};

constexpr std::array<BackendCase, 2> kBackends{{
    {MetadataBackend::Duckdb, "duckdb", kNoBackendAliases},
    {MetadataBackend::Postgres, "postgres", kPostgresAliases},
}};

struct StorageCase {
  CatalogStorage value;
  std::string_view canonical;
};

constexpr std::array<StorageCase, 2> kStorages{{
    {CatalogStorage::Local, "local"},
    {CatalogStorage::Remote, "remote"},
}};

struct OwnershipCase {
  CatalogOwnership value;
  std::string_view canonical;
  std::span<const std::string_view> aliases;
};

constexpr std::array<std::string_view, 0> kNoOwnershipAliases{};
constexpr std::array<std::string_view, 2> kReadWriteAliases{"read_write", "readwrite"};
constexpr std::array<std::string_view, 2> kReadOnlyAliases{"read_only", "readonly"};

constexpr std::array<OwnershipCase, 3> kOwnerships{{
    {CatalogOwnership::Managed, "managed", kNoOwnershipAliases},
    {CatalogOwnership::ReadWrite, "read-write", kReadWriteAliases},
    {CatalogOwnership::ReadOnly, "read-only", kReadOnlyAliases},
}};

std::string MixCase(std::string_view text) {
  std::string mixed(text);
  for (std::size_t index = 0; index < mixed.size(); index++) {
    if (index % 2 == 0) {
      mixed[index] = static_cast<char>(std::toupper(static_cast<unsigned char>(mixed[index])));
    }
  }
  return mixed;
}

bool Spells(std::span<const std::string_view> aliases, std::string_view canonical,
            std::string_view name) {
  return name == canonical ||
         std::ranges::any_of(aliases, [&](std::string_view alias) { return alias == name; });
}

bool IsStorageSpelling(std::string_view name) {
  return std::ranges::any_of(kStorages,
                             [&](const StorageCase& entry) { return entry.canonical == name; });
}

bool IsOwnershipSpelling(std::string_view name) {
  return std::ranges::any_of(kOwnerships, [&](const OwnershipCase& entry) {
    return Spells(entry.aliases, entry.canonical, name);
  });
}

bool IsBackendSpelling(std::string_view name) {
  return std::ranges::any_of(kBackends, [&](const BackendCase& entry) {
    return Spells(entry.aliases, entry.canonical, name);
  });
}

}

TEST_CASE("every backend names itself from the one table", "[metadata_names]") {
  for (const auto& entry : kBackends) {
    REQUIRE((NameOf(entry.value) == entry.canonical));
    REQUIRE((ParseMetadataBackend(entry.canonical) == std::optional(entry.value)));
  }
}

TEST_CASE("every backend parses its aliases", "[metadata_names]") {
  for (const auto& entry : kBackends) {
    for (const auto alias : entry.aliases) {
      REQUIRE((ParseMetadataBackend(alias) == std::optional(entry.value)));
    }
  }
}

TEST_CASE("every storage names itself from the one table", "[metadata_names]") {
  for (const auto& entry : kStorages) {
    REQUIRE((NameOf(entry.value) == entry.canonical));
    REQUIRE((ParseCatalogStorage(entry.canonical) == std::optional(entry.value)));
  }
}

TEST_CASE("every ownership names itself and parses its aliases", "[metadata_names]") {
  for (const auto& entry : kOwnerships) {
    REQUIRE((NameOf(entry.value) == entry.canonical));
    REQUIRE((ParseCatalogOwnership(entry.canonical) == std::optional(entry.value)));
    for (const auto alias : entry.aliases) {
      REQUIRE((ParseCatalogOwnership(alias) == std::optional(entry.value)));
    }
  }
}

TEST_CASE("the backends parse without regard to case", "[metadata_names]") {
  for (const auto& entry : kBackends) {
    REQUIRE((ParseMetadataBackend(MixCase(entry.canonical)) == std::optional(entry.value)));
    for (const auto alias : entry.aliases) {
      REQUIRE((ParseMetadataBackend(MixCase(alias)) == std::optional(entry.value)));
    }
  }
}

TEST_CASE("the storages and ownerships parse without regard to case", "[metadata_names]") {
  for (const auto& entry : kStorages) {
    REQUIRE((ParseCatalogStorage(MixCase(entry.canonical)) == std::optional(entry.value)));
  }
  for (const auto& entry : kOwnerships) {
    REQUIRE((ParseCatalogOwnership(MixCase(entry.canonical)) == std::optional(entry.value)));
    for (const auto alias : entry.aliases) {
      REQUIRE((ParseCatalogOwnership(MixCase(alias)) == std::optional(entry.value)));
    }
  }
}

TEST_CASE("an empty or illegal name parses to nothing", "[metadata_names]") {
  for (const auto name : kIllegalNames) {
    REQUIRE_FALSE(ParseMetadataBackend(name).has_value());
    REQUIRE_FALSE(ParseCatalogStorage(name).has_value());
    REQUIRE_FALSE(ParseCatalogOwnership(name).has_value());
    REQUIRE_FALSE(IsBackendSpelling(name));
    REQUIRE_FALSE(IsStorageSpelling(name));
    REQUIRE_FALSE(IsOwnershipSpelling(name));
  }
}

TEST_CASE("a name of one enum does not parse as another", "[metadata_names]") {
  for (const auto* const name : {"postgres", "postgresql", "pg", "duckdb"}) {
    REQUIRE_FALSE(ParseCatalogStorage(name).has_value());
    REQUIRE_FALSE(ParseCatalogOwnership(name).has_value());
  }
  for (const auto* const name : {"local", "remote", "managed", "read-write", "readonly"}) {
    REQUIRE_FALSE(ParseMetadataBackend(name).has_value());
  }
  for (const auto* const name : {"duckdb", "postgres", "local", "remote", "managed", "read-write",
                                 "read_write", "readwrite", "read-only", "read_only", "readonly"}) {
    REQUIRE((IsBackendSpelling(name) == ParseMetadataBackend(name).has_value()));
    REQUIRE((IsStorageSpelling(name) == ParseCatalogStorage(name).has_value()));
    REQUIRE((IsOwnershipSpelling(name) == ParseCatalogOwnership(name).has_value()));
  }
}

TEST_CASE("an acceptable name list speaks every name of its table", "[metadata_names]") {
  REQUIRE((AcceptableNames(MetadataBackend::Duckdb) == "duckdb, postgres, postgresql, pg"));
  REQUIRE((AcceptableNames(CatalogStorage::Local) == "local, remote"));
  REQUIRE((AcceptableNames(CatalogOwnership::Managed) ==
           "managed, read-write, read_write, readwrite, read-only, read_only, readonly"));
}

TEST_CASE("a value outside the table throws instead of naming a default", "[metadata_names]") {
  const int stray_value = std::stoi("7");
  const auto stray_backend = static_cast<MetadataBackend>(stray_value);
  const auto stray_storage = static_cast<CatalogStorage>(stray_value);
  const auto stray_ownership = static_cast<CatalogOwnership>(stray_value);
  REQUIRE_THROWS_AS(NameOf(stray_backend), duckdb::InternalException);
  REQUIRE_THROWS_AS(NameOf(stray_storage), duckdb::InternalException);
  REQUIRE_THROWS_AS(NameOf(stray_ownership), duckdb::InternalException);
}
