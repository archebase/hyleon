#pragma once

#include "duckdb.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <cstdint>
#include <string>
#include <vector>
using namespace ::hyleon::metadata;

namespace hyleon::storage {
using namespace ::duckdb;

struct LanceRegistryCatalog {
  int64_t catalog_id = 0;
  string name;
  string location;
  ::hyleon::metadata::CatalogStorage storage = ::hyleon::metadata::CatalogStorage::Local;
  ::hyleon::metadata::CatalogOwnership ownership = ::hyleon::metadata::CatalogOwnership::Managed;
  string endpoint;
  [[nodiscard]] bool ReadOnly() const {
    return ownership == ::hyleon::metadata::CatalogOwnership::ReadOnly;
  }
  [[nodiscard]] bool RegistryBacked() const;

  ::hyleon::metadata::MetadataStore* store = nullptr;
};

struct LanceCatalogCapabilities {
  bool registry_backed = false;
  bool can_write = false;
  bool can_register = false;
  bool can_rename = false;
};

LanceCatalogCapabilities LanceCapabilitiesOf(const LanceRegistryCatalog& catalog);

enum class LanceCatalogCapability : uint8_t { Write, Register, Rename };

bool LanceRegistryConfigured(ClientContext& context);

string LanceResolveRegistryLocation(const string& catalog_location, const string& location);

bool LanceRegistryDatasetReadable(ClientContext& context, const string& path);

string LanceRelativizeRegistryLocation(const string& catalog_location, const string& path);

string LanceAllocateTableLocation(const LanceRegistryCatalog& catalog,
                                  const ::hyleon::metadata::SchemaInfo& schema,
                                  const string& table_name);

LanceRegistryCatalog LanceRegistryCatalogOf(const ::hyleon::metadata::CatalogInfo& catalog,
                                            ::hyleon::metadata::MetadataStore* store);
bool TryReadLanceRegistryCatalog(ClientContext& context, const string& name,
                                 LanceRegistryCatalog& result);
bool TryReadLanceRegistryCatalogById(ClientContext& context, int64_t catalog_id,
                                     LanceRegistryCatalog& result);

::hyleon::metadata::CatalogTree LanceRegistrySnapshot(::hyleon::metadata::MetadataStore& store);
std::vector<::hyleon::metadata::SchemaInfo> LanceRegistryListSchemas(
    const ::hyleon::metadata::CatalogTree& tree, int64_t catalog_id);
std::vector<::hyleon::metadata::TableInfo> LanceRegistryListTables(
    const ::hyleon::metadata::CatalogTree& tree, int64_t schema_id);
std::vector<::hyleon::metadata::SchemaInfo> LanceRegistryListSchemas(
    const LanceRegistryCatalog& catalog);
std::vector<::hyleon::metadata::SchemaInfo> LanceRegistryListDroppedSchemas(
    const LanceRegistryCatalog& catalog);
bool LanceRegistryFindSchema(const LanceRegistryCatalog& catalog, const string& name,
                             ::hyleon::metadata::SchemaInfo& result);
::hyleon::metadata::WriteResult LanceRegistryCreateSchema(const LanceRegistryCatalog& catalog,
                                                          const string& name,
                                                          const string& location,
                                                          ::hyleon::metadata::SchemaInfo& result,
                                                          int64_t owner_id = 0);
::hyleon::metadata::WriteResult LanceRegistryRestoreCatalog(
    const LanceRegistryCatalog& catalog, const string& name, const std::optional<string>& new_name,
    ::hyleon::metadata::CatalogInfo& result);
::hyleon::metadata::WriteResult LanceRegistryBeginPurgeCatalog(const LanceRegistryCatalog& catalog,
                                                               const string& name);
::hyleon::metadata::WriteResult LanceRegistryPurgeCatalog(const LanceRegistryCatalog& catalog,
                                                          const string& name);
bool LanceRegistryGetDeletedSchema(const LanceRegistryCatalog& catalog, int64_t catalog_id,
                                   const string& name, ::hyleon::metadata::SchemaInfo& result);
::hyleon::metadata::WriteResult LanceRegistryRestoreSchema(const LanceRegistryCatalog& catalog,
                                                           int64_t catalog_id, const string& name,
                                                           const std::optional<string>& new_name,
                                                           ::hyleon::metadata::SchemaInfo& result);
::hyleon::metadata::WriteResult LanceRegistryBeginPurgeSchema(const LanceRegistryCatalog& catalog,
                                                              int64_t catalog_id,
                                                              const string& name);
::hyleon::metadata::WriteResult LanceRegistryPurgeSchema(const LanceRegistryCatalog& catalog,
                                                         int64_t catalog_id, const string& name);

bool LanceRegistryLookupTable(const LanceRegistryCatalog& catalog, int64_t schema_id,
                              const string& name, ::hyleon::metadata::TableInfo& result);
bool LanceRegistryLookupDroppedTable(const LanceRegistryCatalog& catalog, int64_t schema_id,
                                     const string& name, ::hyleon::metadata::TableInfo& result);
std::vector<::hyleon::metadata::TableInfo> LanceRegistryListTables(
    const LanceRegistryCatalog& catalog, int64_t schema_id);
std::vector<::hyleon::metadata::TableInfo> LanceRegistryListDroppedTables(
    const LanceRegistryCatalog& catalog, int64_t schema_id);
::hyleon::metadata::WriteResult LanceRegistryCreateTable(const LanceRegistryCatalog& catalog,
                                                         int64_t schema_id, const string& name,
                                                         const string& location,
                                                         ::hyleon::metadata::TableInfo& result,
                                                         int64_t owner_id = 0);
::hyleon::metadata::WriteResult LanceRegistryPurgeTable(const LanceRegistryCatalog& catalog,
                                                        int64_t schema_id, const string& name);
::hyleon::metadata::WriteResult LanceRegistryBeginPurgeTable(const LanceRegistryCatalog& catalog,
                                                             int64_t schema_id, const string& name);
::hyleon::metadata::WriteResult LanceRegistryReplaceTable(const LanceRegistryCatalog& catalog,
                                                          int64_t schema_id, const string& name,
                                                          const string& location,
                                                          const string& snapshot_id,
                                                          ::hyleon::metadata::TableInfo& result,
                                                          int64_t owner_id = 0);
::hyleon::metadata::TableUpdateResult LanceRegistryRestoreTable(
    const LanceRegistryCatalog& catalog, int64_t schema_id, const string& name,
    const std::optional<string>& new_name, ::hyleon::metadata::TableInfo& result);
::hyleon::metadata::TableUpdateResult LanceRegistrySetStatisticsRetention(
    const LanceRegistryCatalog& catalog, int64_t table_id, int64_t retention,
    int64_t expected_version);
::hyleon::metadata::TableUpdateResult LanceRegistrySwapTables(const LanceRegistryCatalog& catalog,
                                                              int64_t first_id, int64_t second_id,
                                                              int64_t first_version,
                                                              int64_t second_version);

::hyleon::metadata::TableUpdateResult LanceRegistryMoveTable(const LanceRegistryCatalog& catalog,
                                                             int64_t table_id,
                                                             int64_t new_schema_id,
                                                             const string& new_location,
                                                             int64_t expected_version);

void LanceRegistryAdoptExistingLayout(ClientContext& context, const LanceRegistryCatalog& catalog);

void LanceRegistryRewriteCatalogOwner(ClientContext& context, const string& location,
                                      const string& owner);

void LanceRegistryMaterializeSchema(ClientContext& context, const string& catalog_name,
                                    const ::hyleon::metadata::SchemaInfo& schema);

::hyleon::metadata::TableUpdateResult LanceRegistryUpdateOutcome(
    ::hyleon::metadata::TableUpdateResult result, const string& table_name, const string& retry);

string LanceTombstoneExistsMessage(const string& object, const string& detail, const string& name);

[[noreturn]] void ThrowLanceTombstoneExists(const string& object, const string& detail,
                                            const string& name);

}
