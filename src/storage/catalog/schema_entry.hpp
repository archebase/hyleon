#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "catalog_helpers.hpp"
#include "catalog_state.hpp"
#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "hyleon/storage/catalog/registry.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"

namespace hyleon::storage {

using namespace ::duckdb;

class LanceSchemaEntry final : public DuckSchemaEntry {
public:
  LanceSchemaEntry(Catalog& catalog, CreateSchemaInfo& info,
                   shared_ptr<LanceDirectoryNamespaceConfig> directory_ns,
                   shared_ptr<LanceRestNamespaceConfig> rest_ns);

  unique_ptr<CreateInfo> GetInfo() const override;

  void SetRegistry(shared_ptr<LanceRegistryCatalog> registry,
                   ::hyleon::metadata::SchemaInfo schema);

  bool IsRegistryBacked() const;
  const shared_ptr<LanceRegistryCatalog>& RegistryCatalog() const;
  int64_t RegistrySchemaId() const;
  const ::hyleon::metadata::SchemaInfo& RegistrySchema() const;

  void SetTableDefaultGenerator(DefaultGenerator* generator);

  const shared_ptr<LanceDirectoryNamespaceConfig>& GetDirectoryNamespace() const;

  void CheckWritable(const string& operation);

  optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction,
                                         const EntryLookupInfo& lookup_info) override;

  optional_ptr<CatalogEntry> LookupRegistryTable(ClientContext& context, const string& name,
                                                 int64_t snapshot_tsn);
  void Scan(ClientContext& context, CatalogType type,
            const std::function<void(CatalogEntry&)>& callback) override;
  void Scan(CatalogTransaction transaction, CatalogType type,
            const std::function<void(CatalogEntry&)>& callback) override;

  void Alter(CatalogTransaction transaction, AlterInfo& info) override;

  void DropEntry(ClientContext& context, DropInfo& info) override;

  optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction,
                                         BoundCreateTableInfo& info) override;

private:
public:
  void InvalidateTableEntryDefaults();
  void InvalidateSnapshotEntries();

private:
  class SnapshotTableCache {
  public:
    LanceTableEntry* LookupName(const string& name_key);
    LanceTableEntry* LookupKey(const string& key);
    LanceTableEntry* Insert(const string& key, const string& name_key,
                            unique_ptr<LanceTableEntry> entry);
    void Clear();

  private:
    mutex lock;
    unordered_map<string, unique_ptr<LanceTableEntry>> entries;
    unordered_map<string, LanceTableEntry*> names;
  };

  void InvalidateTableDefaults();

  bool PrepareCreateTableDataset(ClientContext& context, CreateTableInfo& create_info,
                                 LanceCreateTableSetup& setup);
  bool PrepareRestCreateTable(ClientContext& context, CreateTableInfo& create_info,
                              LanceCreateTableSetup& setup);
  bool PrepareRegistryCreateTable(ClientContext& context, CreateTableInfo& create_info,
                                  LanceCreateTableSetup& setup);
  bool PrepareDirectoryCreateTable(ClientContext& context, CreateTableInfo& create_info,
                                   LanceCreateTableSetup& setup);

  shared_ptr<LanceDirectoryNamespaceConfig> directory_ns;
  shared_ptr<LanceRestNamespaceConfig> rest_ns;
  shared_ptr<LanceRegistryCatalog> registry_catalog;
  ::hyleon::metadata::SchemaInfo registry_schema;
  DefaultGenerator* table_default_generator = nullptr;
  SnapshotTableCache snapshot_cache;
};

}
