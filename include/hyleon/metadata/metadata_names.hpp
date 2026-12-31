#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

#include "hyleon/metadata/metadata_store.hpp"

namespace hyleon::metadata {

struct MetadataNameEntry {
  int value = 0;
  std::string_view canonical;
  std::span<const std::string_view> aliases;
};

namespace names {

inline constexpr std::array<std::string_view, 0> kNoBackendAliases{};
inline constexpr std::array<std::string_view, 2> kPostgresAliases{"postgresql", "pg"};
inline constexpr std::array<std::string_view, 0> kNoStorageAliases{};
inline constexpr std::array<std::string_view, 0> kNoOwnershipAliases{};
inline constexpr std::array<std::string_view, 2> kReadWriteAliases{"read_write", "readwrite"};
inline constexpr std::array<std::string_view, 2> kReadOnlyAliases{"read_only", "readonly"};

template <std::size_t Size>
constexpr std::span<const std::string_view> Aliases(
    const std::array<std::string_view, Size>& names) {
  return std::span<const std::string_view>(names.begin(), names.size());
}

inline constexpr std::array<MetadataNameEntry, 2> kMetadataBackends{{
    {static_cast<int>(MetadataBackend::Duckdb), "duckdb", Aliases(kNoBackendAliases)},
    {static_cast<int>(MetadataBackend::Postgres), "postgres", Aliases(kPostgresAliases)},
}};

inline constexpr std::array<MetadataNameEntry, 2> kCatalogStorages{{
    {static_cast<int>(CatalogStorage::Local), "local", Aliases(kNoStorageAliases)},
    {static_cast<int>(CatalogStorage::Remote), "remote", Aliases(kNoStorageAliases)},
}};

inline constexpr std::array<MetadataNameEntry, 3> kCatalogOwnerships{{
    {static_cast<int>(CatalogOwnership::Managed), "managed", Aliases(kNoOwnershipAliases)},
    {static_cast<int>(CatalogOwnership::ReadWrite), "read-write", Aliases(kReadWriteAliases)},
    {static_cast<int>(CatalogOwnership::ReadOnly), "read-only", Aliases(kReadOnlyAliases)},
}};

}

}
