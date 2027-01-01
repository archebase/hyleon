#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "hyleon/metadata/metadata_store.hpp"

namespace hyleon::storage {

using duckdb::Catalog;
using duckdb::CatalogEntry;
using duckdb::ClientContext;
using duckdb::TableCatalogEntry;
using duckdb::vector;
using std::string;

class LanceTableEntry;
}

namespace hyleon::storage {

int64_t LanceResolveTableSnapshotVersion(ClientContext& context, const LanceTableEntry& table);

int64_t LanceEnsureTransactionSnapshot(ClientContext& context, Catalog& catalog,
                                       ::hyleon::metadata::MetadataStore& store);

int64_t LanceEnsureRegistrySnapshot(ClientContext& context,
                                    ::hyleon::metadata::MetadataStore& store);

void LanceAppendTableSnapshotOptions(ClientContext& context, const LanceTableEntry& table,
                                     vector<string>& option_keys, vector<string>& option_values);
bool LanceCanUseCachedDatasetHandle(ClientContext& context, const LanceTableEntry& table);
void LanceAppendRegistrySnapshotOptions(ClientContext& context, Catalog& catalog,
                                        ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                                        vector<string>& option_keys, vector<string>& option_values);

int64_t LanceResolveTransactionTableVersion(ClientContext& context, Catalog& catalog,
                                            ::hyleon::metadata::MetadataStore& store,
                                            int64_t table_id);

void PublishLanceExplicitAppend(ClientContext& context, Catalog& catalog, string dataset_uri,
                                vector<string> option_keys, vector<string> option_values,
                                string cache_key, void* lance_transaction, int64_t table_id,
                                ::hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path);

int64_t LanceRecordDdlCreateTable(ClientContext& context, Catalog& catalog,
                                  ::hyleon::metadata::MetadataStore& store, int64_t schema_id,
                                  const string& name, const string& location, const string& path,
                                  const string& metadata_path, int64_t dataset_version);

void LanceRecordDdlDropTable(ClientContext& context, Catalog& catalog,
                             ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t schema_id, const string& name);
void LanceBeginTableAlter(ClientContext& context, Catalog& catalog,
                          ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                          const string& path, const string& metadata_path, int64_t base_version);
void LanceReserveAppendOnlyMemWalBase(ClientContext& context, const LanceTableEntry& table);
string LanceCrossDatasetConflictMessage();
[[noreturn]] void ThrowLanceCrossDatasetConflict();
bool LanceIsMetadataConflict(const ::hyleon::metadata::MetadataError& error);

void LanceRequireNoActiveWriter(ClientContext& context, Catalog& catalog,
                                ::hyleon::metadata::MetadataStore& store, int64_t table_id);
void LanceThrowIfOptimisticConflict(const string& message);
void LanceRefreshAutoCommitSnapshot(ClientContext& context, Catalog& catalog,
                                    ::hyleon::metadata::MetadataStore& store);
void LanceFinishTableAlter(ClientContext& context, Catalog& catalog, int64_t table_id,
                           int64_t new_version);

struct LanceTrackedTableAlter {
  Catalog* catalog = nullptr;
  int64_t table_id = 0;
  int64_t old_version = 0;
  bool tracked = false;

  int64_t Finish(ClientContext& context, const string& path) const;
  void Settle(ClientContext& context, const string& path) const;
};
LanceTrackedTableAlter LanceTrackedAlterOf(const LanceTableEntry& table);
LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table);
LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table, const string& path,
                                                   const string& metadata_path);
void LanceMarkTableMaintenanceCompaction(ClientContext& context, Catalog& catalog,
                                         ::hyleon::metadata::MetadataStore& store,
                                         int64_t table_id);
void LanceRecordDdlRenameTable(ClientContext& context, Catalog& catalog,
                               ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                               int64_t schema_id, const string& old_name, const string& new_name,
                               const string& path, const string& metadata_path,
                               int64_t base_version);
int64_t LanceRecordDdlCreateSchema(ClientContext& context, Catalog& catalog,
                                   ::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                                   const string& name, const string& location);
void LanceRecordDdlDropSchema(ClientContext& context, Catalog& catalog,
                              ::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                              int64_t schema_id, const string& name);
void LanceRecordDdlCreateIndex(ClientContext& context, Catalog& catalog,
                               ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                               const string& name, const string& index_type,
                               const string& columns_json, const string& params_json,
                               const string& details_json, bool replace_existing);
void LanceRecordDdlDropIndex(ClientContext& context, Catalog& catalog,
                             ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t index_id, int64_t index_version);
void LanceMarkIndexMetadataChanged(ClientContext& context, Catalog& catalog);
void LanceRecordDdlCreatedTable(ClientContext& context, const string& catalog_name,
                                const string& schema_name, const string& table_name,
                                const string& location, const string& path,
                                int64_t dataset_version);

void LanceRunTransactionGc(ClientContext& context, ::hyleon::metadata::MetadataStore& store);

LanceTableEntry* TryResolveLanceTableEntry(ClientContext& context, const string& input);

LanceTableEntry* TryAsLanceTableEntry(CatalogEntry& entry);

LanceTableEntry& RequireLanceTableEntry(TableCatalogEntry& table, const char* caller);

void RefuseCoercedColumnWrite(const LanceTableEntry& table, const char* operation);

void CheckLanceTableWritable(ClientContext& context, const string& input, const char* operation);

void CheckLanceDatasetPathWritable(ClientContext& context, const string& path,
                                   const char* operation);

int64_t ResolveLanceMetadataCatalogId(ClientContext& context, const string& catalog_name);
int64_t ResolveLanceMetadataSchemaId(ClientContext& context, const string& catalog_name,
                                     const string& schema_name);
int64_t ResolveLanceMetadataTableId(ClientContext& context, const string& catalog_name,
                                    const string& schema_name, const string& table_name);

void RequireLanceSchemaCreate(ClientContext& context, int64_t schema_id, const string& catalog_name,
                              const string& schema_name, const char* action);
void RequireLanceCatalogCreate(ClientContext& context, int64_t catalog_id,
                               const string& catalog_name, const char* action);
void RequireLanceTableOwner(ClientContext& context, int64_t table_id, const string& catalog_name,
                            const string& schema_name, const string& table_name,
                            const char* action);

void DropLanceMaterializedTableEntry(ClientContext& context, const std::string& catalog,
                                     const std::string& schema, const std::string& table);
void DropLanceMaterializedSchemaEntry(ClientContext& context, const std::string& catalog,
                                      const std::string& schema);

struct OwnedLanceDataset {
  ::hyleon::metadata::CatalogInfo catalog;
  ::hyleon::metadata::SchemaInfo schema;
  ::hyleon::metadata::TableInfo table;
};

void EnsureLanceOwnedDatasetsRemovable(ClientContext& context,
                                       ::hyleon::metadata::MetadataStore& store,
                                       const std::vector<OwnedLanceDataset>& datasets);

void RemoveLanceOwnedDatasets(ClientContext& context,
                              const std::vector<OwnedLanceDataset>& datasets);

}
