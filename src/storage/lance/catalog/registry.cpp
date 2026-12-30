#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"

#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/location_relative.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <optional>
#include <vector>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::catalog {

namespace {

::hyleon::metadata::MetadataStore& RegistryStore(const LanceRegistryCatalog& catalog) {
  if (catalog.store == nullptr) {
    throw InternalException("the registry catalog \"%s\" carries no metadata store", catalog.name);
  }
  return *catalog.store;
}

}
LanceCatalogCapabilities LanceCapabilitiesOf(const LanceRegistryCatalog& catalog) {
  LanceCatalogCapabilities capabilities;
  switch (catalog.storage) {
    case ::hyleon::metadata::CatalogStorage::Remote:
      capabilities.can_write = catalog.ownership == ::hyleon::metadata::CatalogOwnership::ReadWrite;
      return capabilities;
    case ::hyleon::metadata::CatalogStorage::Local:
    default:
      break;
  }
  switch (catalog.ownership) {
    case ::hyleon::metadata::CatalogOwnership::Managed:
      capabilities.registry_backed = true;
      capabilities.can_write = true;
      capabilities.can_register = true;
      capabilities.can_rename = true;
      return capabilities;
    case ::hyleon::metadata::CatalogOwnership::ReadWrite:
      capabilities.can_write = true;
      capabilities.registry_backed = catalog.store != nullptr;
      return capabilities;
    case ::hyleon::metadata::CatalogOwnership::ReadOnly:
    default:
      return capabilities;
  }
}

bool LanceRegistryCatalog::RegistryBacked() const {
  return LanceCapabilitiesOf(*this).registry_backed;
}

bool LanceRegistryConfigured(ClientContext& context) {
  return MetadataStoreConfigured(context);
}

bool LanceRegistryDatasetReadable(ClientContext& context, const string& path) {
  return static_cast<bool>(LanceOpenPathDataset(context, path));
}

string LanceResolveRegistryLocation(const string& catalog_location, const string& location) {
  if (location.empty()) {
    return LanceNormalizeS3Scheme(catalog_location);
  }
  if (::hyleon::common::text::UriHasScheme(location) || location[0] == '/') {
    return LanceNormalizeS3Scheme(location);
  }
  if (::hyleon::common::text::UriHasScheme(catalog_location)) {
    return ::hyleon::common::text::JoinUrlPath(LanceNormalizeS3Scheme(catalog_location), location);
  }
  return LanceNormalizeS3Scheme(
      duckdb::hyleon::storage::JoinStoragePath(catalog_location, location));
}

string LanceRelativizeRegistryLocation(const string& catalog_location, const string& path) {
  const auto root = LanceNormalizeS3Scheme(catalog_location);
  auto dataset = LanceNormalizeS3Scheme(path);
  string relative;
  if (!LanceLocationStripsRoot(root, dataset, relative)) {
    return dataset;
  }
  return relative;
}

string LanceAllocateTableLocation(const LanceRegistryCatalog& catalog,
                                  const ::hyleon::metadata::SchemaInfo& schema,
                                  const string& table_name) {
  (void)catalog;
  auto file = LanceDatasetDirectoryName(table_name);
  if (schema.location.empty()) {
    return file;
  }
  return duckdb::hyleon::storage::JoinStoragePath(schema.location, file);
}

LanceRegistryCatalog LanceRegistryCatalogOf(const ::hyleon::metadata::CatalogInfo& catalog,
                                            ::hyleon::metadata::MetadataStore* store) {
  LanceRegistryCatalog result;
  result.catalog_id = catalog.id;
  result.name = catalog.name;
  result.location = catalog.location;
  result.storage = catalog.storage;
  result.ownership = catalog.ownership;
  result.endpoint = catalog.endpoint;
  result.store = store;
  return result;
}

bool TryReadLanceRegistryCatalog(ClientContext& context, const string& name,
                                 LanceRegistryCatalog& result) {
  if (!LanceRegistryConfigured(context)) {
    return false;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(name, catalog)) {
    return false;
  }
  result = LanceRegistryCatalogOf(catalog, &store);
  return true;
}

bool TryReadLanceRegistryCatalogById(ClientContext& context, int64_t catalog_id,
                                     LanceRegistryCatalog& result) {
  if (!LanceRegistryConfigured(context)) {
    return false;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalogById(catalog_id, catalog)) {
    return false;
  }
  result = LanceRegistryCatalogOf(catalog, &store);
  return true;
}

::hyleon::metadata::CatalogTree LanceRegistrySnapshot(::hyleon::metadata::MetadataStore& store) {
  return store.ListCatalogTrees(false, false);
}

std::vector<::hyleon::metadata::SchemaInfo> LanceRegistryListSchemas(
    const ::hyleon::metadata::CatalogTree& tree, int64_t catalog_id) {
  std::vector<::hyleon::metadata::SchemaInfo> schemas;
  for (const auto& schema : tree.schemas) {
    if (schema.catalog_id == catalog_id) {
      schemas.push_back(schema);
    }
  }
  return schemas;
}

std::vector<::hyleon::metadata::TableInfo> LanceRegistryListTables(
    const ::hyleon::metadata::CatalogTree& tree, int64_t schema_id) {
  std::vector<::hyleon::metadata::TableInfo> tables;
  for (const auto& table : tree.tables) {
    if (table.schema_id == schema_id) {
      tables.push_back(table);
    }
  }
  return tables;
}

std::vector<::hyleon::metadata::SchemaInfo> LanceRegistryListSchemas(
    const LanceRegistryCatalog& catalog) {
  return RegistryStore(catalog).ListSchemas(catalog.catalog_id);
}

std::vector<::hyleon::metadata::SchemaInfo> LanceRegistryListDroppedSchemas(
    const LanceRegistryCatalog& catalog) {
  return RegistryStore(catalog).ListDroppedSchemas(catalog.catalog_id);
}

bool LanceRegistryFindSchema(const LanceRegistryCatalog& catalog, const string& name,
                             ::hyleon::metadata::SchemaInfo& result) {
  return RegistryStore(catalog).GetSchema(catalog.catalog_id, name, result);
}

::hyleon::metadata::WriteResult LanceRegistryCreateSchema(const LanceRegistryCatalog& catalog,
                                                          const string& name,
                                                          const string& location,
                                                          ::hyleon::metadata::SchemaInfo& result,
                                                          int64_t owner_id) {
  return RegistryStore(catalog).CreateSchema(catalog.catalog_id, name, location, result, owner_id);
}

::hyleon::metadata::WriteResult LanceRegistryRestoreCatalog(
    const LanceRegistryCatalog& catalog, const string& name, const std::optional<string>& new_name,
    ::hyleon::metadata::CatalogInfo& result) {
  return RegistryStore(catalog).RestoreCatalog(name, new_name, result);
}

::hyleon::metadata::WriteResult LanceRegistryBeginPurgeCatalog(const LanceRegistryCatalog& catalog,
                                                               const string& name) {
  return RegistryStore(catalog).BeginPurgeCatalog(name);
}

::hyleon::metadata::WriteResult LanceRegistryPurgeCatalog(const LanceRegistryCatalog& catalog,
                                                          const string& name) {
  return RegistryStore(catalog).PurgeCatalog(name);
}

bool LanceRegistryGetDeletedSchema(const LanceRegistryCatalog& catalog, int64_t catalog_id,
                                   const string& name, ::hyleon::metadata::SchemaInfo& result) {
  return RegistryStore(catalog).GetDeletedSchema(catalog_id, name, result);
}

::hyleon::metadata::WriteResult LanceRegistryRestoreSchema(const LanceRegistryCatalog& catalog,
                                                           int64_t catalog_id, const string& name,
                                                           const std::optional<string>& new_name,
                                                           ::hyleon::metadata::SchemaInfo& result) {
  return RegistryStore(catalog).RestoreSchema(catalog_id, name, new_name, result);
}

::hyleon::metadata::WriteResult LanceRegistryBeginPurgeSchema(const LanceRegistryCatalog& catalog,
                                                              int64_t catalog_id,
                                                              const string& name) {
  return RegistryStore(catalog).BeginPurgeSchema(catalog_id, name);
}

::hyleon::metadata::WriteResult LanceRegistryPurgeSchema(const LanceRegistryCatalog& catalog,
                                                         int64_t catalog_id, const string& name) {
  return RegistryStore(catalog).PurgeSchema(catalog_id, name);
}

bool LanceRegistryLookupTable(const LanceRegistryCatalog& catalog, int64_t schema_id,
                              const string& name, ::hyleon::metadata::TableInfo& result) {
  return RegistryStore(catalog).GetTable(schema_id, name, result);
}

bool LanceRegistryLookupDroppedTable(const LanceRegistryCatalog& catalog, int64_t schema_id,
                                     const string& name, ::hyleon::metadata::TableInfo& result) {
  return RegistryStore(catalog).GetDeletedTable(schema_id, name, result);
}

std::vector<::hyleon::metadata::TableInfo> LanceRegistryListTables(
    const LanceRegistryCatalog& catalog, int64_t schema_id) {
  return RegistryStore(catalog).ListTables(schema_id);
}

std::vector<::hyleon::metadata::TableInfo> LanceRegistryListDroppedTables(
    const LanceRegistryCatalog& catalog, int64_t schema_id) {
  return RegistryStore(catalog).ListDroppedTables(schema_id);
}

::hyleon::metadata::WriteResult LanceRegistryCreateTable(const LanceRegistryCatalog& catalog,
                                                         int64_t schema_id, const string& name,
                                                         const string& location,
                                                         ::hyleon::metadata::TableInfo& result,
                                                         int64_t owner_id) {
  return RegistryStore(catalog).CreateTable(schema_id, name, location, string(), result, owner_id);
}

::hyleon::metadata::WriteResult LanceRegistryPurgeTable(const LanceRegistryCatalog& catalog,
                                                        int64_t schema_id, const string& name) {
  return RegistryStore(catalog).PurgeTable(schema_id, name);
}

::hyleon::metadata::WriteResult LanceRegistryBeginPurgeTable(const LanceRegistryCatalog& catalog,
                                                             int64_t schema_id,
                                                             const string& name) {
  return RegistryStore(catalog).BeginPurgeTable(schema_id, name);
}

::hyleon::metadata::WriteResult LanceRegistryReplaceTable(const LanceRegistryCatalog& catalog,
                                                          int64_t schema_id, const string& name,
                                                          const string& location,
                                                          const string& snapshot_id,
                                                          ::hyleon::metadata::TableInfo& result,
                                                          int64_t owner_id) {
  return RegistryStore(catalog).ReplaceTable(schema_id, name, location, snapshot_id, result,
                                             owner_id);
}

::hyleon::metadata::TableUpdateResult LanceRegistryRestoreTable(
    const LanceRegistryCatalog& catalog, int64_t schema_id, const string& name,
    const std::optional<string>& new_name, ::hyleon::metadata::TableInfo& result) {
  return RegistryStore(catalog).RestoreTable(schema_id, name, new_name, result);
}

::hyleon::metadata::TableUpdateResult LanceRegistrySetStatisticsRetention(
    const LanceRegistryCatalog& catalog, int64_t table_id, int64_t retention,
    int64_t expected_version) {
  return RegistryStore(catalog).SetStatisticsRetention(table_id, retention, expected_version);
}

::hyleon::metadata::TableUpdateResult LanceRegistrySwapTables(const LanceRegistryCatalog& catalog,
                                                              int64_t first_id, int64_t second_id,
                                                              int64_t first_version,
                                                              int64_t second_version) {
  return RegistryStore(catalog).SwapTables(first_id, second_id, first_version, second_version);
}

::hyleon::metadata::TableUpdateResult LanceRegistryMoveTable(const LanceRegistryCatalog& catalog,
                                                             int64_t table_id,
                                                             int64_t new_schema_id,
                                                             const string& new_location,
                                                             int64_t expected_version) {
  return RegistryStore(catalog).MoveTable(table_id, new_schema_id, new_location, expected_version);
}

::hyleon::metadata::TableUpdateResult LanceRegistryUpdateOutcome(
    ::hyleon::metadata::TableUpdateResult result, const string& table_name, const string& retry) {
  if (result != ::hyleon::metadata::TableUpdateResult::VersionConflict) {
    return result;
  }
  throw SerializationException(
      "Table %s was changed concurrently: the version "
      "this statement read is not the one the "
      "registry now holds; run %s again",
      table_name, retry);
}

string LanceTombstoneExistsMessage(const string& object, const string& detail, const string& name) {
  const string label = ::hyleon::common::text::UnfoldAscii(object);
  return object + " \"" + name + "\" already exists: DROP " + label + " left a tombstone that " +
         detail + ". RESTORE " + label + " " + name + " brings it back; PURGE " + label + " " +
         name + " ends it before a new " + ::hyleon::common::text::FoldAscii(object) +
         " can take the name";
}

void ThrowLanceTombstoneExists(const string& object, const string& detail, const string& name) {
  throw CatalogException("%s", LanceTombstoneExistsMessage(object, detail, name));
}

namespace {

std::optional<int64_t> AdoptLanceRegistryDatasetVersion(ClientContext& context,
                                                        const string& path) {
  try {
    const LanceDatasetHandle dataset = LanceOpenPathDataset(context, path);
    if (dataset) {
      return lance_dataset_version(dataset.Handle());
    }
  } catch (const std::exception& error) {
    HyleonRethrowIfFatal(error, ::hyleon::common::failure::FailureGranularity::Row);
    DUCKDB_LOG_WARNING(context, "hyleon: skipping the dataset at %s: %s", path, error.what());
    return std::nullopt;
  }
  return -1;
}

void AdoptLanceRegistryDataset(ClientContext& context, const LanceRegistryCatalog& catalog,
                               const ::hyleon::metadata::SchemaInfo& schema,
                               const string& directory, const string& name) {
  if (!IsSafeLanceDatasetName(name)) {
    return;
  }
  ::hyleon::metadata::TableInfo existing;
  if (LanceRegistryLookupTable(catalog, schema.id, name, existing)) {
    return;
  }
  const auto path =
      duckdb::hyleon::storage::JoinStoragePath(directory, LanceDatasetDirectoryName(name));
  const auto version = AdoptLanceRegistryDatasetVersion(context, path);
  if (!version.has_value()) {
    return;
  }
  if (version.value() < 0) {
    DUCKDB_LOG_WARNING(context, "hyleon: skipping %s: it is not a dataset this session can read",
                       path);
    return;
  }
  ::hyleon::metadata::TableInfo created;
  const auto adopted = LanceRegistryCreateTable(
      catalog, schema.id, name, LanceAllocateTableLocation(catalog, schema, name), created);
  if (::hyleon::metadata::ChangedOrUnchanged(adopted)) {
    return;
  }
  const ::hyleon::metadata::WriteExpectation expectation{::hyleon::metadata::WriteOp::Create,
                                                         "table", name};
  const auto described = ::hyleon::metadata::DescribeWriteFailure(adopted, expectation);
  const std::string failure =
      described.has_value() ? described->message : "an unclassified failure";
  if (adopted == ::hyleon::metadata::WriteResult::Duplicate) {
    DUCKDB_LOG_WARNING(context, "hyleon: not registering %s.%s: %s", schema.name, name, failure);
    return;
  }
  throw InternalException("Cannot adopt the dataset %s.%s: %s", schema.name, name, failure);
}

}
void LanceRegistryRewriteCatalogOwner(ClientContext& context, const string& location,
                                      const string& owner) {
  if (location.empty() || owner.empty() || IsLanceNamespaceServiceLocation(location)) {
    return;
  }
  const auto normalized = NormalizeLanceStorageLocation(location);
  const auto record_path =
      duckdb::hyleon::storage::JoinStoragePath(normalized, kLanceCatalogOwnerFile);
  LanceResolvedStorageOptions const options(context, record_path);
  LanceStorageOptionPointers pointers(options.Keys(), options.Values());
  const auto written =
      lance_object_store_write(options.OpenPath().c_str(), owner.data(), owner.size(),
                               pointers.Keys(), pointers.Values(), pointers.Count());
  if (written != LANCE_STATUS_DONE) {
    throw IOException(
        R"(Cannot record database "%s" as the owner of the storage location "%s": %s)", owner,
        normalized, LanceErrorText(LanceConsumeLastError()));
  }
}

void LanceRegistryAdoptExistingLayout(ClientContext& context, const LanceRegistryCatalog& catalog) {
  if (catalog.ReadOnly() || catalog.store == nullptr) {
    return;
  }
  const auto tree = LanceRegistrySnapshot(*catalog.store);
  for (const auto& schema : LanceRegistryListSchemas(tree, catalog.catalog_id)) {
    if (!LanceRegistryListTables(tree, schema.id).empty() ||
        !LanceRegistryListDroppedTables(catalog, schema.id).empty()) {
      continue;
    }
    const auto directory = LanceResolveRegistryLocation(catalog.location, schema.location);
    vector<string> found;
    for (auto& entry : ListLanceLocation(context, directory)) {
      if (!IsLanceDatasetDirectoryName(entry.name)) {
        continue;
      }
      found.push_back(LanceDatasetNameFromDirectoryName(entry.name));
    }
    std::sort(found.begin(), found.end());
    for (auto& name : found) {
      AdoptLanceRegistryDataset(context, catalog, schema, directory, name);
    }
  }
}

}
