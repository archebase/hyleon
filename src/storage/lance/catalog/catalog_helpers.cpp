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
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "lance_catalog.hpp"
#include "schema_entry.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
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

namespace duckdb::hyleon::storage::lance::catalog {

bool DropMaterializedEntry(CatalogSet& set, CatalogTransaction transaction, const Identifier& name,
                           bool cascade, bool allow_drop_internal,
                           optional_ptr<CatalogEntry> replaced_entry) {
  if (!set.DropEntry(transaction, name, cascade, allow_drop_internal)) {
    return false;
  }
  if (replaced_entry) {
    set.CleanupEntry(*replaced_entry);
  }
  return true;
}

void InvalidateMaterializedTableEntry(ClientContext& context, SchemaCatalogEntry& schema,
                                      const Identifier& table_name) {
  (void)context;
  auto* duck_schema = dynamic_cast<DuckSchemaEntry*>(&schema);
  if (duck_schema == nullptr) {
    return;
  }
  auto& set = duck_schema->GetCatalogSet(CatalogType::TABLE_ENTRY);
  auto transaction = CatalogTransaction(schema.catalog.GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                        VisibilityBound::IncludingUncommitted());
  auto existing_entry = set.GetEntry(transaction, table_name);
  if (!existing_entry) {
    return;
  }
  DropMaterializedEntry(set, transaction, table_name, false, true, existing_entry);
}

string CreateTableModeFromConflict(OnCreateConflict on_conflict) {
  switch (on_conflict) {
    case OnCreateConflict::ERROR_ON_CONFLICT:
    case OnCreateConflict::IGNORE_ON_CONFLICT:
      return "create";
    case OnCreateConflict::REPLACE_ON_CONFLICT:
    case OnCreateConflict::ALTER_ON_CONFLICT:
      return "overwrite";
    default:
      break;
  }
  return "overwrite";
}

string CreateTableOptionValue(const ParsedExpression& expression, const char* option_name) {
  if (expression.GetExpressionClass() != ExpressionClass::CONSTANT) {
    throw BinderException("%s option must be a constant string", option_name);
  }
  const auto& constant = expression.Cast<ConstantExpression>();
  const auto literal = constant.GetLiteral().ToValue();
  if (literal.IsNull()) {
    throw BinderException("%s option cannot be NULL", option_name);
  }
  auto value = literal.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
  value = ::hyleon::common::text::TrimSpaceCopy(std::move(value));
  if (value.empty()) {
    throw BinderException("%s option cannot be empty", option_name);
  }
  return value;
}

optional_ptr<const ParsedExpression> FindCreateTableOption(const CreateTableInfo& create_info,
                                                           const char* option_name) {
  const auto it = create_info.options.find(option_name);
  if (it == create_info.options.end()) {
    return nullptr;
  }
  if (!it->second) {
    throw BinderException("%s option cannot be NULL", option_name);
  }
  return *it->second;
}

string ReadCreateTableStringOption(const CreateTableInfo& create_info, const char* option_name) {
  const auto option = FindCreateTableOption(create_info, option_name);
  if (!option) {
    return "";
  }
  return CreateTableOptionValue(*option, option_name);
}

string GetCreateTableDataStorageVersionOption(const CreateTableInfo& create_info) {
  return ReadCreateTableStringOption(create_info, "data_storage_version");
}

void CaptureDirectoryNamespaceNames(optional_ptr<ClientContext> context,
                                    LanceDirectoryNamespaceConfig& ns) {
  ns.names_captured = true;
  ns.captured_names.clear();
  for (auto& name : ListDirectoryNamespaceTables(ns)) {
    string presence_error;
    if (DirectoryNamespaceDatasetPresence(context, ns, name, presence_error) !=
        LanceDatasetPresence::MISSING) {
      ns.captured_names.push_back(std::move(name));
    }
  }
}

shared_ptr<LanceDirectoryNamespaceConfig> MakeSchemaDirectoryNamespace(
    const shared_ptr<LanceDirectoryNamespaceConfig>& parent, const string& schema_name) {
  auto ns = make_shared_ptr<LanceDirectoryNamespaceConfig>();
  ns->root = duckdb::hyleon::storage::JoinStoragePath(parent->root, schema_name);
  ns->option_keys = parent->option_keys;
  ns->option_values = parent->option_values;
  return ns;
}

bool EnableMemWalForCreateTable(const CreateTableInfo& create_info, bool rest_namespace) {
  return !rest_namespace && create_info.partition_keys.empty();
}

void CleanupFailedMemWalDataset(ClientContext& context, const LanceCreateTableSetup& setup) {
  try {
    RemoveLanceDatasetAt(context, setup.dataset_path);
    LanceInvalidateColumnStatsForPath(setup.dataset_path);
  } catch (const std::exception& error) {
    DUCKDB_LOG_WARNING(context,
                       "hyleon: failed to clean up the dataset whose MemWAL "
                       "initialization failed "
                       "at %s: %s",
                       setup.dataset_path, error.what());
  }
}

void InitializeCreatedMemWal(ClientContext& context, const LanceCreateTableSetup& setup,
                             LanceDatasetHandle& dataset,
                             const vector<string>& primary_key_columns) {
  try {
    LanceInitializeMemWalForNewTable(dataset.Handle(), primary_key_columns);
  } catch (...) {
    if (!setup.replaced_dataset) {
      dataset = LanceDatasetHandle();
      CleanupFailedMemWalDataset(context, setup);
    }
    throw;
  }
}

void PersistCreateTableDefaultsAndConstraints(ClientContext& context, CreateTableInfo& create_info,
                                              const LanceCreateTableSetup& setup,
                                              bool enable_mem_wal) {
  if (create_info.columns.LogicalColumnCount() > 0 || !create_info.constraints.empty()) {
    auto dataset = LanceOpenResolvedDataset(context, setup.dataset_path, setup.option_keys,
                                            setup.option_values);
    if (!dataset) {
      throw IOException(
          LanceSuccessText("Failed to reopen the Lance dataset to store the "
                           "table defaults and constraints: " +
                               setup.dataset_path,
                           LanceErrorText(LanceConsumeLastError())));
    }
    for (const auto& col : create_info.columns.Logical()) {
      if (!col.HasDefaultValue()) {
        continue;
      }
      auto default_expr = col.DefaultValue().ToString();
      auto rc = lance_dataset_update_field_metadata(dataset.Handle(), col.Name().c_str(),
                                                    kLanceFieldDefaultExprMetadataKey,
                                                    default_expr.c_str());
      if (rc != 0) {
        auto message = "Failed to store the default expression for column " + col.Name() +
                       " in the Lance dataset: " + setup.dataset_path;
        dataset = LanceDatasetHandle();
        throw IOException(message + LanceFormatErrorSuffix());
      }
    }
    LancePersistConstraints(dataset.Handle(), create_info.constraints);
    const auto primary_key_columns = LancePrimaryKeyColumns(create_info.constraints);
    if (enable_mem_wal) {
      InitializeCreatedMemWal(context, setup, dataset, primary_key_columns);
    } else if (primary_key_columns.size() > 1) {
      InitializeCreatedMemWal(context, setup, dataset, primary_key_columns);
      if (lance_dataset_mem_wal_detach(dataset.Handle()) != 0) {
        if (!setup.replaced_dataset) {
          dataset = LanceDatasetHandle();
          CleanupFailedMemWalDataset(context, setup);
        }
        throw IOException("Failed to store the primary key metadata in the Lance dataset" +
                          LanceFormatErrorSuffix());
      }
    }
  }
}

CopyInfo BuildLanceCreateTableAsCopyInfo(const LanceCreateTableAsTarget& target,
                                         const CreateTableInfo& create_info,
                                         const string& data_storage_version) {
  auto mode = target.registry_backed ? string("overwrite")
                                     : CreateTableModeFromConflict(create_info.on_conflict);
  CopyInfo copy_info;
  copy_info.is_from = false;
  copy_info.format = "lance";
  copy_info.file_path = target.dataset_path;
  copy_info.options["mode"] = {Value(mode)};
  if (!data_storage_version.empty()) {
    copy_info.options["data_storage_version"] = {Value(data_storage_version)};
  }
  return copy_info;
}

void ApplyPendingTableEntryRemoval(SchemaCatalogEntry* schema, Catalog* catalog,
                                   const string& name) {
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema);
  if (lance_schema == nullptr) {
    return;
  }
  auto& set = lance_schema->GetCatalogSet(CatalogType::TABLE_ENTRY);
  CatalogTransaction const drop_tx(catalog->GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                   VisibilityBound::IncludingUncommitted());
  auto existing = set.GetEntry(drop_tx, Identifier(name));
  if (existing) {
    DropMaterializedEntry(set, drop_tx, Identifier(name), false, true, existing);
  }
  lance_schema->InvalidateTableEntryDefaults();
}

void ApplyPendingCatalogDrops(ClientContext& context, transaction_t txid) {
  for (const auto& drop : TakePendingEntries<PendingCatalogDrop>(txid)) {
    ApplyPendingTableEntryRemoval(drop.schema, drop.catalog, drop.name);
  }
  (void)context;
}

void ApplyPendingCatalogAlters(ClientContext& context, transaction_t txid) {
  for (const auto& alter : TakePendingEntries<PendingCatalogAlter>(txid)) {
    ApplyPendingTableEntryRemoval(alter.schema, alter.catalog, alter.name);
  }
  (void)context;
}

void ApplyPendingCatalogRenames(ClientContext& context, transaction_t txid) {
  for (const auto& rename : TakePendingEntries<PendingCatalogRename>(txid)) {
    ApplyPendingTableEntryRemoval(rename.schema, rename.catalog, rename.old_name);
  }
  (void)context;
}

void ApplyPendingSchemaDrops(ClientContext& context, transaction_t txid) {
  auto drops = TakePendingEntries<PendingSchemaDrop>(txid);
  for (const auto& drop : drops) {
    auto* lance_catalog = dynamic_cast<LanceCatalog*>(drop.catalog);
    if (lance_catalog == nullptr) {
      continue;
    }
    auto& set = lance_catalog->GetSchemaCatalogSet();
    CatalogTransaction const drop_tx(lance_catalog->GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                     VisibilityBound::IncludingUncommitted());
    auto existing = set.GetEntry(drop_tx, Identifier(drop.name));
    if (existing) {
      DropMaterializedEntry(set, drop_tx, Identifier(drop.name), true, true, existing);
    }
  }
  (void)context;
}

void CheckLanceCatalogWritable(Catalog& catalog, const string& operation) {
  auto* lance_catalog = dynamic_cast<LanceCatalog*>(&catalog);
  if (lance_catalog != nullptr) {
    lance_catalog->CheckWritable(operation);
  }
}

void LanceSchemaEntry::CheckWritable(const string& operation) {
  CheckLanceCatalogWritable(catalog, operation);
}

void LanceRegistryMaterializeSchema(ClientContext& context, const string& catalog_name,
                                    const ::hyleon::metadata::SchemaInfo& schema) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  auto* lance_catalog = dynamic_cast<LanceCatalog*>(&catalog);
  if (lance_catalog == nullptr) {
    throw InternalException(
        R"(Cannot materialize the restored schema "%s": catalog "%s" is not a Lance catalog)",
        schema.name, catalog_name);
  }
  lance_catalog->CreateRegistrySchema(context, schema);
}

void LanceTableEntry::CheckCatalogWritable(const string& operation) const {
  CheckLanceCatalogWritable(catalog, operation);
}

void LanceRenameTable(ClientContext& context, LanceSchemaEntry& schema_entry, AlterInfo& info) {
  auto& rename = info.Cast<RenameTableInfo>();
  const auto& table_name = rename.GetQualifiedName().Name().GetIdentifierName();
  if (!schema_entry.IsRegistryBacked()) {
    auto* catalog = dynamic_cast<LanceCatalog*>(&schema_entry.catalog);
    if (catalog != nullptr && catalog->IsRemoteNamespace()) {
      throw NotImplementedException(
          "Cannot rename \"%s\": this catalog is a remote namespace, where "
          "renaming a table is the "
          "operation of the service that owns it. Hyleon renames a table when "
          "the row that records "
          "it is its own, which is what a catalog registered by CREATE "
          "DATABASE gives it",
          table_name);
    }
    throw NotImplementedException(
        "Cannot rename \"%s\": this catalog is a directory namespace, where a "
        "table name is the "
        "dataset directory below the catalog root. Renaming without moving "
        "data needs a catalog "
        "registered by CREATE DATABASE, whose tables are rows of the registry",
        table_name);
  }
  const auto& registry = schema_entry.RegistryCatalog();
  const auto new_name = rename.new_table_name.GetIdentifierName();
  if (!IsSafeLanceDatasetName(new_name)) {
    ThrowUnsafeLanceName("table", new_name);
  }
  ::hyleon::metadata::TableInfo row;
  if (!LanceRegistryLookupTable(*registry, schema_entry.RegistrySchemaId(), table_name, row)) {
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, rename.GetQualifiedName().Name(),
                                         string());
  }
  RequireLanceTableOwner(context, row.id, schema_entry.catalog.GetName().GetIdentifierName(),
                         schema_entry.name.GetIdentifierName(), table_name,
                         "ALTER TABLE ... RENAME TO");
  auto lookup_transaction = CatalogTransaction(schema_entry.catalog, context);
  auto existing = schema_entry.LookupEntry(
      lookup_transaction, EntryLookupInfo(CatalogType::TABLE_ENTRY, rename.GetQualifiedName()));
  auto* lance_entry = existing ? TryAsLanceTableEntry(*existing) : nullptr;
  if (lance_entry == nullptr) {
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, rename.GetQualifiedName().Name(),
                                         string());
  }
  ::hyleon::metadata::TableInfo other;
  if (LanceRegistryLookupTable(*registry, schema_entry.RegistrySchemaId(), new_name, other)) {
    throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY, rename.new_table_name);
  }
  const int64_t old_version = LanceResolveTableSnapshotVersion(context, *lance_entry);
  LanceRecordDdlRenameTable(context, schema_entry.catalog, *registry->store, row.id,
                            schema_entry.RegistrySchemaId(), table_name, new_name,
                            lance_entry->DatasetUri(), lance_entry->DisplayUri(), old_version);
  auto renamed = lance_entry->Renamed(rename.new_table_name);
  if (!renamed) {
    throw InternalException("Failed to rename Lance table entry");
  }
  RecordPendingEntry<PendingCatalogRename>(
      TransactionId(context, schema_entry.catalog),
      {&schema_entry, &schema_entry.catalog, schema_entry.RegistrySchemaId(), table_name, new_name,
       unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(renamed))});
}

bool LanceSchemaEntry::PrepareDirectoryCreateTable(ClientContext& context,
                                                   CreateTableInfo& create_info,
                                                   LanceCreateTableSetup& setup) {
  if (!IsSafeLanceDatasetName(create_info.GetTableName().GetIdentifierName())) {
    ThrowUnsafeLanceNameForStatement("dataset", "CREATE TABLE",
                                     create_info.GetTableName().GetIdentifierName());
  }
  if (!directory_ns || directory_ns->root.empty()) {
    ThrowDirectoryNamespaceRootMissing();
  }

  setup.dataset_path = duckdb::hyleon::storage::JoinStoragePath(
      directory_ns->root,
      LanceDatasetDirectoryName(create_info.GetTableName().GetIdentifierName()));
  const auto& table_name = create_info.GetTableName().GetIdentifierName();

  const bool name_taken = DirectoryNamespaceTableExists(*directory_ns, table_name);
  string presence_error;
  auto presence = LanceDatasetPresence::MISSING;
  if (name_taken) {
    presence =
        DirectoryNamespaceDatasetPresence(context, *directory_ns, table_name, presence_error);
  }
  const bool replace_requested = create_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT;
  if (presence == LanceDatasetPresence::UNREADABLE && !replace_requested) {
    throw IOException(UnreadableLanceDatasetError(table_name, presence_error));
  }
  const bool exists = presence == LanceDatasetPresence::READABLE;
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && exists) {
    InvalidateTableDefaults();
    return false;
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && exists) {
    ThrowLanceRelationExists(table_name);
  }
  if (name_taken && !exists) {
    InvalidateMaterializedTableEntry(context, *this, Identifier(table_name));
    if (presence == LanceDatasetPresence::MISSING) {
      RemoveLanceDatasetAt(context, setup.dataset_path);
      LanceInvalidateColumnStatsForPath(setup.dataset_path);
    } else {
      RemoveDirectoryNamespaceTable(context, *directory_ns, {table_name, setup.dataset_path});
    }
  } else if (exists && replace_requested) {
    setup.replaced_dataset = true;
  }

  setup.option_keys = directory_ns->option_keys;
  setup.option_values = directory_ns->option_values;
  return true;
}

}  // namespace duckdb::hyleon::storage::lance::catalog

namespace duckdb::hyleon::storage::lance::sql {

using namespace duckdb::hyleon::storage::lance::catalog;

void DropMaterializedTableEntry(ClientContext& context, const RegistrationPath& path) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(path.catalog));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(path.schema)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  if (!schema_entry) {
    return;
  }
  InvalidateMaterializedTableEntry(context, *schema_entry, Identifier(path.table));
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get());
  if (lance_schema != nullptr) {
    lance_schema->InvalidateTableEntryDefaults();
  }
}

void InvalidateTableDefaultsAfterWrite(ClientContext& context, const RegistrationPath& path) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(path.catalog));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(path.schema)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  if (!schema_entry) {
    return;
  }
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get());
  if (lance_schema == nullptr) {
    return;
  }
  lance_schema->InvalidateTableEntryDefaults();
}
}  // namespace duckdb::hyleon::storage::lance::sql
