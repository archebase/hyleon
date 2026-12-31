#pragma once

#include <cstdint>

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/lance_storage.hpp"

namespace duckdb {
class CatalogEntry;
class ClientContext;
struct AlterInfo;
struct CatalogTransaction;
}

namespace hyleon::storage {

using duckdb::AlterInfo;
using duckdb::BaseStatistics;
using duckdb::CatalogEntry;
using duckdb::CatalogTransaction;
using duckdb::column_t;
using duckdb::ColumnList;
using duckdb::CreateTableInfo;
using duckdb::FunctionData;
using duckdb::InternalException;
using duckdb::SchemaCatalogEntry;
using duckdb::shared_ptr;
using duckdb::TableFunction;
using duckdb::TableStorageInfo;
using duckdb::unique_ptr;
using duckdb::vector;
using std::string;

enum class LanceNamespaceKind : uint8_t { Directory, Rest };

struct LanceNamespaceTableConfig {
  LanceNamespaceKind kind = LanceNamespaceKind::Rest;

  string root;
  vector<string> option_keys;
  vector<string> option_values;

  LanceNamespaceEndpointOptions endpoint_options;
  string table_id;
  string display_uri;

  [[nodiscard]] bool IsDirectory() const {
    return kind == LanceNamespaceKind::Directory;
  }
};

class LanceTableEntry final : public TableCatalogEntry {
public:
  LanceTableEntry(Catalog& catalog, SchemaCatalogEntry& schema, CreateTableInfo& info,
                  string dataset_uri);
  LanceTableEntry(Catalog& catalog, SchemaCatalogEntry& schema, CreateTableInfo& info,
                  LanceNamespaceTableConfig config);

  unique_ptr<CatalogEntry> AlterEntry(ClientContext& context, AlterInfo& info) override;
  unique_ptr<CatalogEntry> AlterEntry(CatalogTransaction transaction, AlterInfo& info) override;

  unique_ptr<CatalogEntry> Copy(ClientContext& context) const override;

  unique_ptr<LanceTableEntry> Renamed(const Identifier& new_name) const;

  TableFunction GetScanFunction(ClientContext& context,
                                unique_ptr<FunctionData>& bind_data) override;

  const ColumnList& GetColumns() const override {
    return columns;
  }

  unique_ptr<BaseStatistics> GetStatistics([[maybe_unused]] ClientContext& context,
                                           [[maybe_unused]] column_t column_id) override {
    return nullptr;
  }

  TableStorageInfo GetStorageInfo([[maybe_unused]] ClientContext& context) override {
    return {};
  }

  const string& DatasetUri() const {
    return dataset_uri;
  }
  const string& DisplayUri() const {
    return display_uri.empty() ? dataset_uri : display_uri;
  }
  void SetCachedDatasetEntry(shared_ptr<LanceDatasetCacheEntry> entry) {
    cached_dataset_entry = std::move(entry);
  }
  const shared_ptr<LanceDatasetCacheEntry>& CachedDatasetEntry() const {
    return cached_dataset_entry;
  }
  void SetDisplayUri(string uri) {
    display_uri = std::move(uri);
  }
  bool IsNamespaceBacked() const {
    return namespace_config != nullptr;
  }
  const LanceNamespaceTableConfig& NamespaceConfig() const {
    if (!namespace_config) {
      throw InternalException("LanceTableEntry is not namespace-backed");
    }
    return *namespace_config;
  }

  bool IsUnreadableDataset() const {
    return !unreadable_error.empty();
  }
  const string& UnreadableDatasetError() const {
    return unreadable_error;
  }
  void SetUnreadableDataset(string error) {
    unreadable_error = std::move(error);
  }

  bool IsPartitioned() const {
    return !partition_column.empty();
  }
  const string& PartitionColumn() const {
    return partition_column;
  }
  void SetPartitionMetadata(::hyleon::metadata::MetadataStore* store, int64_t table_id) {
    partition_store = store;
    partition_table_id = table_id;
  }
  ::hyleon::metadata::MetadataStore* PartitionStore() const {
    return partition_store;
  }
  int64_t PartitionTableId() const {
    return partition_table_id;
  }
  void SetRegistryMetadata(::hyleon::metadata::MetadataStore* store, int64_t table_id) {
    registry_store = store;
    registry_table_id = table_id;
  }
  ::hyleon::metadata::MetadataStore* RegistryStore() const {
    return registry_store;
  }
  int64_t RegistryTableId() const {
    return registry_table_id;
  }

  bool HasCoercedColumns() const {
    return !coerced_column_names.empty();
  }
  const vector<string>& CoercedColumnNames() const {
    return coerced_column_names;
  }
  void SetCoercedColumnNames(vector<string> names) {
    coerced_column_names = std::move(names);
  }

  void CheckCatalogWritable(const string& operation) const;

private:
  void CopyEntryStateTo(LanceTableEntry& target) const;

  string dataset_uri;
  string display_uri;
  unique_ptr<LanceNamespaceTableConfig> namespace_config;
  vector<string> coerced_column_names;
  string partition_column;
  ::hyleon::metadata::MetadataStore* partition_store = nullptr;
  int64_t partition_table_id = 0;
  ::hyleon::metadata::MetadataStore* registry_store = nullptr;
  int64_t registry_table_id = 0;
  string unreadable_error;
  shared_ptr<LanceDatasetCacheEntry> cached_dataset_entry;

  ColumnList columns;
};

}
