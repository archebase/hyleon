#include "../transaction/transaction_manager.hpp"
#include "catalog_helpers.hpp"
#include "catalog_state.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/catalog/default/default_schemas.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/execution/operator/scan/physical_empty_result.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/location_relative.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/delete.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"
#include "duckdb/hyleon/storage/lance/transaction/pending_transaction_entries.hpp"
#include "duckdb/hyleon/storage/lance/transaction/update.hpp"
#include "duckdb/hyleon/storage/lance/transaction/write.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "lance_catalog.hpp"
#include "schema_entry.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

using namespace duckdb::hyleon::storage::lance::catalog;
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance::index;
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance::transaction;
using namespace duckdb::hyleon::auth;
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance {

using namespace ::duckdb::hyleon::storage::lance::catalog;
using namespace ::duckdb::hyleon::storage::lance::transaction;

void CheckLanceDatasetPathWritable(ClientContext& context, const string& path,
                                   const char* operation) {
  if (path.empty()) {
    return;
  }
  for (auto& database : DatabaseManager::Get(context).GetDatabases(context)) {
    auto* lance_catalog = dynamic_cast<LanceCatalog*>(&database->GetCatalog());
    if (lance_catalog != nullptr && lance_catalog->OwnsDatasetPath(path)) {
      lance_catalog->CheckWritable(operation);
      return;
    }
  }
}

int64_t LanceEnsureTransactionSnapshot(ClientContext& context, Catalog& catalog,
                                       ::hyleon::metadata::MetadataStore& store) {
  auto& transaction = Transaction::Get(context, catalog);
  auto* manager = TryLanceManager(transaction);
  if (manager == nullptr) {
    return 0;
  }
  return manager->EnsureSnapshot(context, TransactionId(transaction), store);
}

int64_t LanceEnsureRegistrySnapshot(ClientContext& context,
                                    ::hyleon::metadata::MetadataStore& store) {
  for (const auto& catalog : store.ListCatalogs()) {
    Catalog* duck_catalog = nullptr;
    try {
      duck_catalog = &Catalog::GetCatalog(context, Identifier(catalog.name));
    } catch (...) {
      continue;
    }
    return LanceEnsureTransactionSnapshot(context, *duck_catalog, store);
  }
  return 0;
}

int64_t LanceResolveTransactionTableVersion(ClientContext& context, Catalog& catalog,
                                            ::hyleon::metadata::MetadataStore& store,
                                            int64_t table_id) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return 0;
  }
  const auto txid = TransactionId(context, catalog);
  (void)manager->EnsureSnapshot(context, txid, store);
  return manager->ResolveTableVersion(txid, table_id, store);
}

void LanceAppendTableSnapshotOptions(ClientContext& context, const LanceTableEntry& table,
                                     vector<string>& option_keys, vector<string>& option_values) {
  auto* store = table.RegistryStore();
  if (store == nullptr || table.RegistryTableId() <= 0) {
    return;
  }
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, table.catalog);
  if (manager == nullptr) {
    return;
  }
  const auto txid = TransactionId(context, table.catalog);
  (void)manager->EnsureSnapshot(context, txid, *store);
  manager->AppendSnapshotOptions(txid, table.RegistryTableId(), *store, option_keys, option_values);
}

void LanceAppendRegistrySnapshotOptions(ClientContext& context, Catalog& catalog,
                                        ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                                        vector<string>& option_keys,
                                        vector<string>& option_values) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return;
  }
  const auto txid = TransactionId(context, catalog);
  (void)manager->EnsureSnapshot(context, txid, store);
  manager->AppendSnapshotOptions(txid, table_id, store, option_keys, option_values);
}

bool LanceCanUseCachedDatasetHandle(ClientContext& context, const LanceTableEntry& table) {
  if (table.RegistryStore() == nullptr || table.RegistryTableId() <= 0) {
    return false;
  }
  try {
    auto* manager = TryTransactionManager<LanceTransactionManager>(context, table.catalog);
    if (manager == nullptr) {
      return false;
    }
    return !manager->HasOwnWrites(TransactionId(context, table.catalog));
  } catch (...) {
    return false;
  }
}

void PublishLanceExplicitAppend(ClientContext& context, Catalog& catalog, string dataset_uri,
                                vector<string> option_keys, vector<string> option_values,
                                string cache_key, void* lance_transaction, int64_t table_id,
                                ::hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path) {
  auto& transaction = Transaction::Get(context, catalog);
  auto* manager = TryLanceManager(transaction);
  if (manager == nullptr || store == nullptr || table_id <= 0) {
    ReleaseLanceTransaction(lance_transaction);
    throw InternalException("PublishLanceExplicitAppend requires LanceTransactionManager");
  }
  manager->PublishExplicitAppend(
      context, transaction,
      MakeLancePendingAppend(std::move(dataset_uri), std::move(option_keys),
                             std::move(option_values), std::move(cache_key), lance_transaction,
                             table_id, store, write_mode, metadata_path));
}

int64_t LanceRecordDdlCreateTable(ClientContext& context, Catalog& catalog,
                                  ::hyleon::metadata::MetadataStore& store, int64_t schema_id,
                                  const string& name, const string& location, const string& path,
                                  const string& metadata_path, int64_t dataset_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  return manager.RecordDdlCreateTable(context, catalog, store, schema_id, name, location, path,
                                      metadata_path, dataset_version);
}

void LanceRecordDdlDropTable(ClientContext& context, Catalog& catalog,
                             ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t schema_id, const string& name) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlDropTable(context, catalog, store, table_id, schema_id, name);
}

void LanceBeginTableAlter(ClientContext& context, Catalog& catalog,
                          ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                          const string& path, const string& metadata_path, int64_t base_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  (void)manager.BeginTableAlter(context, catalog, store, table_id, path, metadata_path,
                                base_version);
}

void LanceRefreshAutoCommitSnapshot(ClientContext& context, Catalog& catalog,
                                    ::hyleon::metadata::MetadataStore& store) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return;
  }
  manager->RefreshAutoCommitSnapshot(context, TransactionId(context, catalog), store);
}

void LanceFinishTableAlter(ClientContext& context, Catalog& catalog, int64_t table_id,
                           int64_t new_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.FinishTableAlter(context, catalog, table_id, new_version);
}

void LanceMarkTableMaintenanceCompaction(ClientContext& context, Catalog& catalog,
                                         ::hyleon::metadata::MetadataStore& store,
                                         int64_t table_id) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.MarkMaintenanceCompaction(context, TransactionId(context, catalog), store, table_id);
}

int64_t LanceTrackedTableAlter::Finish(ClientContext& context, const string& path) const {
  if (!tracked) {
    return old_version;
  }
  const int64_t new_version = LanceDatasetLatestVersion(context, path);
  LanceFinishTableAlter(context, *catalog, table_id, new_version);
  return new_version;
}

void LanceTrackedTableAlter::Settle(ClientContext& context, const string& path) const {
  if (!tracked) {
    return;
  }
  HyleonRunIgnoringExceptions([&] {
    const int64_t new_version = LanceDatasetLatestVersion(context, path);
    if (new_version > old_version) {
      LanceFinishTableAlter(context, *catalog, table_id, new_version);
    }
  });
}

LanceTrackedTableAlter LanceTrackedAlterOf(const LanceTableEntry& table) {
  LanceTrackedTableAlter alter;
  alter.catalog = &table.catalog;
  alter.table_id = table.RegistryTableId();
  alter.tracked = table.RegistryStore() != nullptr && alter.table_id > 0;
  return alter;
}

LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table) {
  return LanceBeginTrackedTableAlter(context, table, table.DatasetUri(), table.DisplayUri());
}

LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table, const string& path,
                                                   const string& metadata_path) {
  auto alter = LanceTrackedAlterOf(table);
  if (!alter.tracked) {
    return alter;
  }
  alter.old_version = LanceResolveTableSnapshotVersion(context, table);
  LanceBeginTableAlter(context, table.catalog, *table.RegistryStore(), alter.table_id, path,
                       metadata_path, alter.old_version);
  return alter;
}

void LanceReserveAppendOnlyMemWalBase(ClientContext& context, const LanceTableEntry& table) {
  if (table.RegistryTableId() <= 0 || table.RegistryStore() == nullptr ||
      !LancePrimaryKeyColumns(table.GetConstraints()).empty()) {
    return;
  }
  const int64_t old_version = LanceResolveTableSnapshotVersion(context, table);
  LanceBeginTableAlter(context, table.catalog, *table.RegistryStore(), table.RegistryTableId(),
                       table.DatasetUri(), table.DisplayUri(), old_version);
}

void LanceRecordDdlRenameTable(ClientContext& context, Catalog& catalog,
                               ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                               int64_t schema_id, const string& old_name, const string& new_name,
                               const string& path, const string& metadata_path,
                               int64_t base_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlRenameTable(context, catalog, store, table_id, schema_id, old_name, new_name,
                               path, metadata_path, base_version);
}

int64_t LanceRecordDdlCreateSchema(ClientContext& context, Catalog& catalog,
                                   ::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                                   const string& name, const string& location) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  return manager.RecordDdlCreateSchema(context, catalog, store, catalog_id, name, location);
}

void LanceRecordDdlDropSchema(ClientContext& context, Catalog& catalog,
                              ::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                              int64_t schema_id, const string& name) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlDropSchema(context, catalog, store, catalog_id, schema_id, name);
}

void LanceRecordDdlCreateIndex(ClientContext& context, Catalog& catalog,
                               ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                               const string& name, const string& index_type,
                               const string& columns_json, const string& params_json,
                               const string& details_json, bool replace_existing) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlCreateIndex(context, catalog, store, table_id, name, index_type, columns_json,
                               params_json, details_json, replace_existing);
}

void LanceRecordDdlDropIndex(ClientContext& context, Catalog& catalog,
                             ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t index_id, int64_t index_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlDropIndex(context, catalog, store, table_id, index_id, index_version);
}

void LanceMarkIndexMetadataChanged(ClientContext& context, Catalog& catalog) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return;
  }
  manager->MarkIndexMetadataChanged(context, catalog);
}
void LanceRecordDdlCreatedTable(ClientContext& context, const string& catalog_name,
                                const string& schema_name, const string& table_name,
                                const string& location, const string& path,
                                int64_t dataset_version) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(schema_name)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  auto* lance_schema = schema_entry ? dynamic_cast<LanceSchemaEntry*>(schema_entry.get()) : nullptr;
  if (lance_schema == nullptr || !lance_schema->IsRegistryBacked() ||
      lance_schema->RegistryCatalog() == nullptr) {
    throw InternalException("CTAS requires a registry-backed Lance catalog");
  }
  auto& registry = *lance_schema->RegistryCatalog();
  ::hyleon::metadata::SchemaInfo schema;
  if (!LanceRegistryFindSchema(registry, schema_name, schema)) {
    throw CatalogException(R"(Schema "%s" is not registered in catalog "%s")", schema_name,
                           catalog_name);
  }
  auto& store = *registry.store;
  const auto display_path = LanceResolveRegistryLocation(registry.location, location);
  const auto table_id = LanceRecordDdlCreateTable(context, catalog, store, schema.id, table_name,
                                                  location, path, display_path, dataset_version);
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  auto dataset = LanceOpenResolvedDataset(context, open_path, option_keys, option_values);
  if (!dataset) {
    throw IOException("Failed to reopen the CTAS dataset" + LanceFormatErrorSuffix());
  }
  CreateTableInfo info(*schema_entry, Identifier(table_name));
  info.internal = true;
  info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
  vector<string> coerced;
  LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                  &coerced);
  auto entry = make_uniq<LanceTableEntry>(catalog, *schema_entry, info, open_path);
  entry->SetDisplayUri(LanceResolveRegistryLocation(registry.location, location));
  entry->SetPartitionMetadata(&store, table_id);
  entry->SetRegistryMetadata(&store, table_id);
  entry->SetCoercedColumnNames(std::move(coerced));
  LanceApplyTableCommentMetadata(dataset.Handle(), *entry);
  auto transaction = CatalogTransaction(catalog, context);
  auto* entry_ptr = entry.get();
  LogicalDependencyList const dependencies;
  if (!lance_schema->GetCatalogSet(CatalogType::TABLE_ENTRY)
           .CreateEntry(transaction, Identifier(table_name), std::move(entry), dependencies)) {
    throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY, Identifier(table_name));
  }
  RecordPendingEntry<PendingCatalogCreate>(
      TransactionId(context, catalog), {lance_schema->RegistrySchemaId(), table_name, entry_ptr});
}

void DropLanceMaterializedTableEntry(ClientContext& context, const std::string& catalog_name,
                                     const std::string& schema_name,
                                     const std::string& table_name) {
  DropMaterializedTableEntry(context, {catalog_name, schema_name, table_name});
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(schema_name)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  if (schema_entry) {
    if (auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get())) {
      lance_schema->InvalidateSnapshotEntries();
    }
  }
}

void DropLanceMaterializedSchemaEntry(ClientContext& context, const std::string& catalog_name,
                                      const std::string& schema_name) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  auto* duck_catalog = dynamic_cast<DuckCatalog*>(&catalog);
  if (duck_catalog == nullptr) {
    return;
  }
  auto& set = duck_catalog->GetSchemaCatalogSet();
  auto transaction = CatalogTransaction(catalog.GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                        VisibilityBound::IncludingUncommitted());
  auto existing = set.GetEntry(transaction, Identifier(schema_name));
  if (existing) {
    DropMaterializedEntry(set, transaction, Identifier(schema_name), false, true, existing);
  }
}
}  // namespace duckdb::hyleon::storage::lance
