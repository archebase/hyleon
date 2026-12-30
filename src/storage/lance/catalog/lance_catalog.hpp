#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"

#include "catalog_helpers.hpp"
#include "catalog_state.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "schema_entry.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

class LanceCatalog final : public DuckCatalog {
public:
  using DuckCatalog::PlanDelete;
  using DuckCatalog::PlanMergeInto;

  LanceCatalog(AttachedDatabase& db, shared_ptr<LanceDirectoryNamespaceConfig> directory_ns,
               shared_ptr<LanceRestNamespaceConfig> rest_ns, bool read_only,
               shared_ptr<LanceRegistryCatalog> registry, string read_only_reason);

  [[nodiscard]] bool IsRemoteNamespace() const;

  [[nodiscard]] string ReadOnlyRefusal(const string& operation) const;

  [[nodiscard]] bool IsReadOnly() const;

  void CheckWritable(const string& operation) const;

  [[nodiscard]] bool OwnsDatasetPath(const string& path) const;

  using DuckCatalog::PlanUpdate;

  ErrorData SupportsCreateTable(BoundCreateTableInfo& info) override;

  PhysicalOperator& PlanUpdate(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalUpdate& op) override;

  PhysicalOperator& PlanInsert(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalInsert& op, optional_ptr<PhysicalOperator> plan) override;

  PhysicalOperator& PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalDelete& op, PhysicalOperator& plan) override;

  PhysicalOperator& PlanMergeInto(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalMergeInto& op, PhysicalOperator& plan) override;

  PhysicalOperator& PlanCreateTableAs(ClientContext& context, PhysicalPlanGenerator& planner,
                                      LogicalCreateTable& op, PhysicalOperator& plan) override;

  PhysicalOperator& PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalDelete& op) override;

  optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction,
                                          CreateSchemaInfo& info) override;

  optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction,
                                                const EntryLookupInfo& schema_lookup,
                                                OnEntryNotFound if_not_found) override;

  void DropSchema(ClientContext& context, DropInfo& info) override;

  void DiscoverDirectorySchemas(ClientContext& context);

  [[nodiscard]] optional<Identifier> GetDefaultSchema() const override;

  void Initialize(bool load_builtin) override;

  void ReplaceDefaultSchemaWithLanceSchema(CatalogTransaction transaction);

private:
public:
  optional_ptr<SchemaCatalogEntry> LookupRegistrySchemaAtSnapshot(
      ClientContext& context, const ::hyleon::metadata::SchemaInfo& row);

  void ScanSchemas(ClientContext& context,
                   std::function<void(SchemaCatalogEntry&)> callback) override;

  optional_ptr<CatalogEntry> CreateRegistrySchema(ClientContext& context,
                                                  const ::hyleon::metadata::SchemaInfo& row);

  void AttachRegistryGenerator(ClientContext& context, LanceSchemaEntry& schema_entry,
                               const ::hyleon::metadata::SchemaInfo& row);

private:
  PhysicalOperator& PlanRemoteCreateTableAs(ClientContext& context, PhysicalPlanGenerator& planner,
                                            LogicalCreateTable& op, PhysicalOperator& plan,
                                            CreateTableInfo& create_info,
                                            const string& data_storage_version);
  LanceCreateTableAsOutcome PrepareCreateTableAsTarget(ClientContext& context,
                                                       LogicalCreateTable& op,
                                                       CreateTableInfo& create_info,
                                                       LanceCreateTableAsTarget& target);

  optional_ptr<CatalogEntry> CreateDirectorySchema(const Identifier& name, bool internal);

  [[nodiscard]] bool SupportsSchemaDirectories() const;

  void CreateSchemaDirectory(const string& schema_name);

  bool SchemaDirectoryExists(const string& schema_name);

  void RemoveDirectorySchema(const string& schema_name);

  bool initialized = false;
  shared_ptr<LanceDirectoryNamespaceConfig> directory_ns;
  shared_ptr<LanceRestNamespaceConfig> rest_ns;
  bool read_only = false;
  string read_only_reason;
  shared_ptr<LanceRegistryCatalog> registry;
  mutex versioned_schema_lock;
  unordered_map<int64_t, unique_ptr<LanceSchemaEntry>> versioned_schemas;
  mutex snapshot_schema_lock;
  unordered_map<string, pair<int64_t, ::hyleon::metadata::SchemaInfo>> snapshot_schemas;
};

}  // namespace duckdb::hyleon::storage::lance::catalog
