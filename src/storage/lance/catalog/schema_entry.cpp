#include "schema_entry.hpp"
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
#include "hyleon/metadata/metadata_write_policy.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

LanceSchemaEntry::LanceSchemaEntry(Catalog& catalog, CreateSchemaInfo& info,
                                   shared_ptr<LanceDirectoryNamespaceConfig> directory_ns,
                                   shared_ptr<LanceRestNamespaceConfig> rest_ns)
    : DuckSchemaEntry(catalog, info),
      directory_ns(std::move(directory_ns)),
      rest_ns(std::move(rest_ns)) {}

unique_ptr<CreateInfo> LanceSchemaEntry::GetInfo() const {
  auto info = DuckSchemaEntry::GetInfo();
  if (name.GetIdentifierName() == kLanceDefaultSchema) {
    info->Cast<CreateSchemaInfo>().on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
  }
  return info;
}

void LanceSchemaEntry::SetRegistry(shared_ptr<LanceRegistryCatalog> registry,
                                   ::hyleon::metadata::SchemaInfo schema) {
  registry_catalog = std::move(registry);
  registry_schema = std::move(schema);
}

bool LanceSchemaEntry::IsRegistryBacked() const {
  return registry_catalog != nullptr;
}

const shared_ptr<LanceRegistryCatalog>& LanceSchemaEntry::RegistryCatalog() const {
  return registry_catalog;
}

int64_t LanceSchemaEntry::RegistrySchemaId() const {
  return registry_schema.id;
}

const ::hyleon::metadata::SchemaInfo& LanceSchemaEntry::RegistrySchema() const {
  return registry_schema;
}

void LanceSchemaEntry::SetTableDefaultGenerator(DefaultGenerator* generator) {
  table_default_generator = generator;
}

const shared_ptr<LanceDirectoryNamespaceConfig>& LanceSchemaEntry::GetDirectoryNamespace() const {
  return directory_ns;
}

optional_ptr<CatalogEntry> LanceSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                         const EntryLookupInfo& lookup_info) {
  if (lookup_info.GetCatalogType() != CatalogType::TABLE_ENTRY || !IsRegistryBacked()) {
    return DuckSchemaEntry::LookupEntry(transaction, lookup_info);
  }
  if (transaction.transaction == nullptr || transaction.context == nullptr) {
    return DuckSchemaEntry::LookupEntry(transaction, lookup_info);
  }
  const auto txid = transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
  const auto name = lookup_info.GetEntryIdentifier().GetIdentifierName();
  if (AnyPendingEntry<PendingCatalogDrop>(txid, LookupCatalogName(RegistrySchemaId(), name))) {
    return nullptr;
  }
  if (auto* created = FindPendingEntry<PendingCatalogCreate>(
          txid, LookupCatalogName(RegistrySchemaId(), name))) {
    return created;
  }
  if (auto* altered = FindPendingEntry<PendingCatalogAlter>(
          txid, LookupCatalogName(RegistrySchemaId(), name))) {
    return altered;
  }
  if (AnyPendingEntry<PendingCatalogRename>(txid, LookupCatalogName(RegistrySchemaId(), name))) {
    return nullptr;
  }
  if (auto* renamed = FindPendingEntry<PendingCatalogRename>(
          txid, LookupCatalogName(RegistrySchemaId(), name, true))) {
    return renamed;
  }
  if (!registry_catalog || (registry_catalog->store == nullptr) ||
      registry_catalog->store->Backend() != ::hyleon::metadata::MetadataBackend::Postgres) {
    return DuckSchemaEntry::LookupEntry(transaction, lookup_info);
  }
  auto& context = transaction.GetContext();
  const auto snapshot_tsn =
      LanceEnsureTransactionSnapshot(context, catalog, *registry_catalog->store);
  return LookupRegistryTable(context, name, snapshot_tsn);
}

void LanceSchemaEntry::Alter(CatalogTransaction transaction, AlterInfo& info) {
  if (info.type == AlterType::ALTER_TABLE &&
      info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::RENAME_TABLE) {
    auto& context = transaction.GetContext();
    CheckWritable("ALTER TABLE");
    if (!IsRegistryBacked()) {
      CheckLanceStatementIsAutoCommit(context);
    }
    LanceRenameTable(context, *this, info);
    return;
  }
  auto& set = GetCatalogSet(info.GetCatalogType());
  optional_ptr<CatalogEntry> entry;
  if (IsRegistryBacked() && info.GetCatalogType() == CatalogType::TABLE_ENTRY &&
      transaction.context != nullptr) {
    entry = LookupEntry(transaction,
                        EntryLookupInfo(CatalogType::TABLE_ENTRY, info.GetQualifiedName()));
  } else {
    entry = set.GetEntry(transaction, info.GetQualifiedName().Name());
  }
  auto* lance_entry = entry ? TryAsLanceTableEntry(*entry) : nullptr;

  if (lance_entry == nullptr) {
    DuckSchemaEntry::Alter(transaction, info);
    return;
  }

  auto& context = transaction.GetContext();
  CheckWritable("ALTER TABLE");
  RequireLanceTableOwner(context, lance_entry->RegistryTableId(),
                         catalog.GetName().GetIdentifierName(),
                         lance_entry->ParentSchema().name.GetIdentifierName(),
                         lance_entry->name.GetIdentifierName(), "ALTER TABLE");
  if (info.type == AlterType::CHANGE_OWNERSHIP) {
    CheckLanceStatementIsAutoCommit(context);
    auto system_tx = CatalogTransaction::GetSystemTransaction(catalog.GetDatabase());
    system_tx.context = &context;
    if (!set.AlterOwnership(system_tx, info.Cast<ChangeOwnershipInfo>())) {
      throw CatalogException("Couldn't change ownership!");
    }
    return;
  }

  if (IsRegistryBacked() && lance_entry->RegistryTableId() > 0) {
    const string path = lance_entry->DatasetUri();
    auto alter =
        LanceBeginTrackedTableAlter(context, *lance_entry, path, lance_entry->DisplayUri());
    unique_ptr<CatalogEntry> updated;
    try {
      updated = lance_entry->AlterEntry(context, info);
    } catch (...) {
      alter.Settle(context, path);
      throw;
    }
    if (updated == nullptr) {
      alter.Finish(context, path);
      return;
    }
    alter.Finish(context, path);
    RecordPendingEntry<PendingCatalogAlter>(
        TransactionId(context, catalog),
        {this, &catalog, RegistrySchemaId(), info.GetQualifiedName().Name().GetIdentifierName(),
         std::move(updated)});
    return;
  }

  CheckLanceStatementIsAutoCommit(context);
  info.allow_internal = true;
  if (info.type == AlterType::SET_COMMENT) {
    auto& comment = info.Cast<SetCommentInfo>();
    string display_uri;
    LanceDatasetHandle dataset = LanceOpenTableDataset(context, *lance_entry, display_uri);
    try {
      LanceUpdateTableComment(dataset.Handle(), display_uri, comment.comment_value);
    } catch (...) {
      dataset = LanceDatasetHandle();
      throw;
    }
    dataset = LanceDatasetHandle();
    LanceInvalidateDatasetCacheForTable(context, *lance_entry);
  }
  auto system_tx = CatalogTransaction::GetSystemTransaction(catalog.GetDatabase());
  system_tx.context = &context;

  if (!set.AlterEntry(system_tx, info.GetQualifiedName().Name(), info)) {
    throw CatalogException::MissingEntry(info.GetCatalogType(), info.GetQualifiedName().Name(),
                                         string());
  }
}

void LanceSchemaEntry::DropEntry(ClientContext& context, DropInfo& info) {
  if (info.type != CatalogType::TABLE_ENTRY) {
    DuckSchemaEntry::DropEntry(context, info);
    return;
  }
  const bool registry_backed = IsRegistryBacked();
  if (!registry_backed) {
    CheckLanceStatementIsAutoCommit(context);
  }

  auto transaction = GetCatalogTransaction(context);
  auto& set = GetCatalogSet(info.type);
  optional_ptr<CatalogEntry> existing_entry;
  if (registry_backed && info.type == CatalogType::TABLE_ENTRY) {
    existing_entry = LookupEntry(
        transaction, EntryLookupInfo(CatalogType::TABLE_ENTRY, info.GetQualifiedName()));
  } else {
    existing_entry = set.GetEntry(transaction, info.GetQualifiedName().Name());
  }
  if (!existing_entry) {
    throw InternalException("Failed to drop entry \"%s\" - entry could not be found",
                            info.GetQualifiedName().Name().GetIdentifierName());
  }
  auto* lance_entry = TryAsLanceTableEntry(*existing_entry);
  if (lance_entry == nullptr) {
    DuckSchemaEntry::DropEntry(context, info);
    return;
  }
  CheckWritable("DROP TABLE");
  RequireLanceTableOwner(context, lance_entry->RegistryTableId(),
                         catalog.GetName().GetIdentifierName(), name.GetIdentifierName(),
                         lance_entry->name.GetIdentifierName(), "DROP TABLE");
  auto cache_key = LanceBuildDatasetCacheKeyForTable(context, *lance_entry);
  auto existing_type = existing_entry->type;

  if (registry_backed) {
    const auto txid = TransactionId(context, catalog);
    RecordPendingEntry<PendingCatalogDrop>(
        txid,
        {this, &catalog, RegistrySchemaId(), info.GetQualifiedName().Name().GetIdentifierName()});
    LanceRecordDdlDropTable(context, catalog, *RegistryCatalog()->store,
                            lance_entry->RegistryTableId(), RegistrySchemaId(),
                            info.GetQualifiedName().Name().GetIdentifierName());
    LanceInvalidateDatasetCacheForTable(context, *lance_entry);
    return;
  }

  UnregisterTable(context, {catalog.GetName().GetIdentifierName(), name.GetIdentifierName(),
                            info.GetQualifiedName().Name().GetIdentifierName()});

  const auto& table_name = info.GetQualifiedName().Name().GetIdentifierName();
  if (rest_ns) {
    const auto target = ResolveRestNamespaceTarget(context, *rest_ns);
    auto table_id = ResolveRestTableId(context, *rest_ns, target, table_name).table_id;
    string drop_error;
    if (!TryLanceNamespaceDropTable(context, target, table_id, drop_error)) {
      ThrowLanceNamespaceDropTable(drop_error);
    }
  } else {
    if (!IsSafeLanceDatasetName(table_name)) {
      ThrowUnsafeLanceNameForStatement("dataset", "DROP TABLE", table_name);
    }
    if (!directory_ns || directory_ns->root.empty()) {
      ThrowDirectoryNamespaceRootMissing();
    }
    LanceInvalidateColumnStatsForPath(duckdb::hyleon::storage::JoinStoragePath(
        directory_ns->root, LanceDatasetDirectoryName(table_name)));
    DropDirectoryNamespaceTable(*directory_ns, table_name);
  }

  if (existing_type != CatalogType::TABLE_ENTRY && existing_type != CatalogType::VIEW_ENTRY) {
    throw InternalException("Unexpected catalog entry type for DROP TABLE: %s",
                            CatalogTypeToString(existing_type));
  }

  auto system_transaction = CatalogTransaction::GetSystemTransaction(catalog.GetDatabase());
  if (!DropMaterializedEntry(set, system_transaction, info.GetQualifiedName().Name(), info.cascade,
                             true, existing_entry)) {
    throw InternalException("Could not drop element because of an internal error");
  }

  LanceInvalidateDatasetCache(context, cache_key);
  InvalidateTableDefaults();
}

optional_ptr<CatalogEntry> LanceSchemaEntry::CreateTable(CatalogTransaction transaction,
                                                         BoundCreateTableInfo& info) {
  CheckWritable("CREATE TABLE");
  auto& create_info = info.Base();
  if (create_info.temporary) {
    throw NotImplementedException("Lance ATTACH TYPE LANCE does not support TEMPORARY tables");
  }
  auto& context = transaction.GetContext();
  const auto catalog_name = catalog.GetName().GetIdentifierName();
  const auto schema_name = name.GetIdentifierName();
  const int64_t schema_id = IsRegistryBacked()
                                ? RegistrySchemaId()
                                : ResolveLanceMetadataSchemaId(context, catalog_name, schema_name);
  RequireLanceSchemaCreate(context, schema_id, catalog_name, schema_name, "CREATE TABLE");
  const int64_t owner_id = duckdb::hyleon::auth::CurrentRoleId(context).value_or(0);
  const bool registry_tx = IsRegistryBacked() && !context.transaction.IsAutoCommit();
  if (!registry_tx) {
    CheckLanceStatementIsAutoCommit(context);
  }
  auto data_storage_version = GetCreateTableDataStorageVersionOption(create_info);
  const bool enable_mem_wal = EnableMemWalForCreateTable(create_info, rest_ns != nullptr);
  LanceCreateTableSetup setup;

  if (!PrepareCreateTableDataset(context, create_info, setup)) {
    return nullptr;
  }

  vector<string> names;
  vector<LogicalType> types;
  names.reserve(create_info.columns.LogicalColumnCount());
  types.reserve(create_info.columns.LogicalColumnCount());
  for (const auto& col : create_info.columns.Logical()) {
    names.push_back(col.Name().GetIdentifierName());
    types.push_back(col.Type());
  }

  LanceWriterSink sink(std::move(names), std::move(types));
  sink.BuildSchema(context);
  LanceApplyColumnNullability(sink.Schema(),
                              LanceColumnNullability(create_info.columns, create_info.constraints));

  auto mode = IsRegistryBacked() ? string("overwrite")
                                 : CreateTableModeFromConflict(create_info.on_conflict);
  const char* const data_storage_version_ptr =
      data_storage_version.empty() ? nullptr : data_storage_version.c_str();

  if (!IsRegistryBacked()) {
    UnregisterTable(context, {catalog.GetName().GetIdentifierName(), name.GetIdentifierName(),
                              create_info.GetTableName().GetIdentifierName()});
  }

  sink.Open(context, setup.dataset_path, mode.c_str(), setup.option_keys, setup.option_values,
            {data_storage_version_ptr, true, false}, {});
  auto rc = sink.Finish();
  if (rc != 0) {
    throw IOException("Failed to finalize Lance dataset write" + LanceFormatErrorSuffix());
  }

  PersistCreateTableDefaultsAndConstraints(context, create_info, setup, enable_mem_wal);

  if (setup.replaced_dataset) {
    LanceDropReplacedVersionsAfterWrite(context, setup.dataset_path, setup.option_keys,
                                        setup.option_values);
    InvalidateMaterializedTableEntry(context, *this,
                                     Identifier(create_info.GetTableName().GetIdentifierName()));
  }

  if (IsRegistryBacked()) {
    if (registry_tx) {
      const int64_t dataset_version = LanceDatasetLatestVersion(context, setup.dataset_path);
      const auto display_path =
          LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location);
      const int64_t table_id =
          LanceRecordDdlCreateTable(context, catalog, *RegistryCatalog()->store, RegistrySchemaId(),
                                    setup.registry_table_name, setup.registry_location,
                                    setup.dataset_path, display_path, dataset_version);
      CreateTableInfo local_info(*this, Identifier(setup.registry_table_name));
      local_info.columns = create_info.columns.Copy();
      for (const auto& constraint : create_info.constraints) {
        local_info.constraints.push_back(constraint->Copy());
      }
      auto entry = make_uniq<LanceTableEntry>(catalog, *this, local_info, setup.dataset_path);
      entry->SetDisplayUri(
          LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location));
      entry->SetRegistryMetadata(RegistryCatalog()->store, table_id);
      auto* entry_ptr = entry.get();
      LogicalDependencyList const dependencies;
      if (!GetCatalogSet(CatalogType::TABLE_ENTRY)
               .CreateEntry(transaction, Identifier(setup.registry_table_name), std::move(entry),
                            dependencies)) {
        throw CatalogException("Could not create table \"%s\"", setup.registry_table_name);
      }
      RecordPendingEntry<PendingCatalogCreate>(
          TransactionId(context, catalog),
          {RegistrySchemaId(), setup.registry_table_name, entry_ptr});
      InvalidateTableDefaults();
      return entry_ptr;
    }
    ::hyleon::metadata::TableInfo created;
    if (setup.registry_replaces_row) {
      ::hyleon::metadata::RequireChanged(
          LanceRegistryReplaceTable(*RegistryCatalog(), RegistrySchemaId(),
                                    setup.registry_table_name, setup.registry_location, string(),
                                    created, owner_id),
          ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Create, "table",
                                               setup.registry_table_name});
    } else {
      ::hyleon::metadata::RequireChanged(
          LanceRegistryCreateTable(*RegistryCatalog(), RegistrySchemaId(),
                                   setup.registry_table_name, setup.registry_location, created,
                                   owner_id),
          ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Create, "table",
                                               setup.registry_table_name});
    }
    if (!create_info.partition_keys.empty()) {
      const auto& key = create_info.partition_keys[0]->Cast<ColumnRefExpression>();
      ::hyleon::metadata::PartitionSpecInfo spec;
      spec.table_id = created.id;
      spec.partition_column = key.ColumnNames().back().GetIdentifierName();
      spec.partition_method = "RANGE";
      spec.spec_json = R"({"column":")" + spec.partition_column + R"(","method":"RANGE"})";
      auto partition_result = RegistryCatalog()->store->CreatePartitionSpec(spec);
      if (partition_result == ::hyleon::metadata::WriteResult::Duplicate) {
        throw CatalogException("partition specification already exists for table \"%s\"",
                               setup.registry_table_name);
      }
    }
    const int64_t dataset_version = LanceDatasetLatestVersion(context, setup.dataset_path);
    RegistryCatalog()->store->RecordDatasetBaseline(
        created.id, dataset_version,
        LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location));
  }

  InvalidateTableDefaults();
  return nullptr;
}

void LanceSchemaEntry::InvalidateTableEntryDefaults() {
  InvalidateTableDefaults();
}

void LanceSchemaEntry::InvalidateSnapshotEntries() {
  lock_guard<mutex> const guard(snapshot_entries_lock);
  snapshot_entries.clear();
  snapshot_name_entries.clear();
}

void LanceSchemaEntry::InvalidateTableDefaults() {
  if (table_default_generator == nullptr) {
    return;
  }
  table_default_generator->created_all_entries = false;
}

optional_ptr<CatalogEntry> LanceSchemaEntry::LookupRegistryTable(ClientContext& context,
                                                                 const string& name,
                                                                 int64_t snapshot_tsn) {
  const auto name_key = name + ":" + to_string(snapshot_tsn);
  {
    lock_guard<mutex> const guard(snapshot_entries_lock);
    auto found = snapshot_name_entries.find(name_key);
    if (found != snapshot_name_entries.end()) {
      return found->second;
    }
  }
  ::hyleon::metadata::TableInfo row;
  if (!registry_catalog->store->LookupCatalogTable(RegistrySchemaId(), name, snapshot_tsn, row)) {
    return nullptr;
  }
  const auto key = to_string(row.id) + ":" + to_string(snapshot_tsn);
  {
    lock_guard<mutex> const guard(snapshot_entries_lock);
    auto found = snapshot_entries.find(key);
    if (found != snapshot_entries.end()) {
      return found->second.get();
    }
  }
  const auto path = LanceResolveRegistryLocation(registry_catalog->location, row.location);
  LanceResolvedStorageOptions const options(context, path);
  vector<string> keys = options.Keys();
  vector<string> values = options.Values();
  LanceAppendRegistrySnapshotOptions(context, catalog, *registry_catalog->store, row.id, keys,
                                     values);
  auto dataset = LanceOpenResolvedDataset(context, options.OpenPath(), keys, values);
  if (!dataset) {
    CreateTableInfo unreadable_info(*this, Identifier(row.name));
    unreadable_info.internal = true;
    unreadable_info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
    auto unreadable =
        make_uniq<LanceTableEntry>(catalog, *this, unreadable_info, options.OpenPath());
    unreadable->SetDisplayUri(path);
    unreadable->SetRegistryMetadata(registry_catalog->store, row.id);
    unreadable->SetUnreadableDataset(LanceErrorText(LanceConsumeLastError()));
    lock_guard<mutex> const guard(snapshot_entries_lock);
    // Concurrent scans can both miss the cache and build the same entry. The
    // loser must return the stored entry; returning its local unique_ptr after
    // emplace failed used to leave a dangling CatalogEntry in the scan result.
    auto [it, inserted] = snapshot_entries.emplace(key, std::move(unreadable));
    if (!inserted) {
      return it->second.get();
    }
    auto* ptr = it->second.get();
    snapshot_name_entries.emplace(name_key, ptr);
    return ptr;
  }
  CreateTableInfo info(*this, Identifier(row.name));
  info.internal = true;
  info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
  ::hyleon::metadata::PartitionSpecInfo spec;
  if (registry_catalog->store->GetPartitionSpec(row.id, spec)) {
    info.partition_keys.push_back(
        make_uniq<ColumnRefExpression>(Identifier(spec.partition_column)));
  }
  vector<string> coerced;
  LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                  &coerced);
  auto entry = make_uniq<LanceTableEntry>(catalog, *this, info, options.OpenPath());
  entry->SetDisplayUri(path);
  entry->SetPartitionMetadata(registry_catalog->store, row.id);
  entry->SetRegistryMetadata(registry_catalog->store, row.id);
  entry->SetCoercedColumnNames(std::move(coerced));
  LanceApplyTableCommentMetadata(dataset.Handle(), *entry);
  lock_guard<mutex> const guard(snapshot_entries_lock);
  // Two concurrent duckdb_tables() scans (for example from the two calls in the
  // pg_class view) can both miss the registry snapshot cache for the same table.
  // Keep the existing entry on insertion failure and return its pointer; never
  // return the local unique_ptr that emplace has just destroyed.
  auto [it, inserted] = snapshot_entries.emplace(key, std::move(entry));
  if (!inserted) {
    return it->second.get();
  }
  auto* ptr = it->second.get();
  snapshot_name_entries.emplace(name_key, ptr);
  return ptr;
}

void LanceSchemaEntry::Scan(ClientContext& context, CatalogType type,
                            const std::function<void(CatalogEntry&)>& callback) {
  if (!IsRegistryBacked() || type != CatalogType::TABLE_ENTRY || !registry_catalog ||
      (registry_catalog->store == nullptr) ||
      registry_catalog->store->Backend() != ::hyleon::metadata::MetadataBackend::Postgres) {
    DuckSchemaEntry::Scan(context, type, callback);
    return;
  }
  auto transaction = CatalogTransaction(catalog, context);
  Scan(transaction, type, callback);
}

void LanceSchemaEntry::Scan(CatalogTransaction transaction, CatalogType type,
                            const std::function<void(CatalogEntry&)>& callback) {
  if (!IsRegistryBacked() || type != CatalogType::TABLE_ENTRY || transaction.context == nullptr ||
      !registry_catalog || (registry_catalog->store == nullptr) ||
      registry_catalog->store->Backend() != ::hyleon::metadata::MetadataBackend::Postgres) {
    DuckSchemaEntry::Scan(transaction, type, callback);
    return;
  }
  auto& context = transaction.GetContext();
  const auto txid = transaction.transaction == nullptr
                        ? 0
                        : transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
  const auto snapshot_tsn =
      LanceEnsureTransactionSnapshot(context, catalog, *registry_catalog->store);
  vector<::hyleon::metadata::TableInfo> rows;
  registry_catalog->store->ListCatalogTables(RegistrySchemaId(), snapshot_tsn, rows);
  for (auto& row : rows) {
    auto entry = LookupEntry(transaction, EntryLookupInfo(CatalogType::TABLE_ENTRY,
                                                          QualifiedName(Identifier(row.name))));
    if (entry) {
      callback(*entry);
    }
  }
  if (txid != 0) {
    for (auto* entry :
         ListPendingEntries<PendingCatalogCreate>(txid, PendingCatalogLookup{RegistrySchemaId()})) {
      callback(*entry);
    }
  }
}

bool LanceSchemaEntry::PrepareCreateTableDataset(ClientContext& context,
                                                 CreateTableInfo& create_info,
                                                 LanceCreateTableSetup& setup) {
  if (rest_ns) {
    return PrepareRestCreateTable(context, create_info, setup);
  }
  if (IsRegistryBacked()) {
    return PrepareRegistryCreateTable(context, create_info, setup);
  }
  return PrepareDirectoryCreateTable(context, create_info, setup);
}

bool LanceSchemaEntry::PrepareRestCreateTable(ClientContext& context, CreateTableInfo& create_info,
                                              LanceCreateTableSetup& setup) {
  const auto target = ResolveRestNamespaceTarget(context, *rest_ns);
  const auto& leaf_id = create_info.GetTableName().GetIdentifierName();
  auto table_id = ResolveRestTableId(context, *rest_ns, target, leaf_id);
  auto table_id_for_ops = table_id.table_id;
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && table_id.exists) {
    InvalidateTableDefaults();
    return false;
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && table_id.exists) {
    ThrowLanceRelationExists(leaf_id);
  }
  if (create_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT && table_id.exists) {
    string drop_error;
    if (!TryLanceNamespaceDropTable(context, target, table_id_for_ops, drop_error)) {
      ThrowLanceNamespaceDropTable(drop_error);
    }
  }

  auto created = CreateRestNamespaceTable(
      *rest_ns, leaf_id, table_id_for_ops,
      [&](const string& create_id, LanceNamespaceTableDescription& out) {
        return TryLanceNamespaceCreateEmptyTable(context, target, create_id, out);
      });
  setup.dataset_path = LanceNormalizeS3Scheme(created.description.location);
  setup.option_keys = std::move(created.description.option_keys);
  setup.option_values = std::move(created.description.option_values);
  return true;
}

bool LanceSchemaEntry::PrepareRegistryCreateTable(ClientContext& context,
                                                  CreateTableInfo& create_info,
                                                  LanceCreateTableSetup& setup) {
  setup.registry_table_name = create_info.GetTableName().GetIdentifierName();
  if (!IsSafeLanceDatasetName(setup.registry_table_name)) {
    ThrowUnsafeLanceNameForStatement("dataset", "CREATE TABLE", setup.registry_table_name);
  }
  const auto location_option = FindCreateTableOption(create_info, "location");
  if (location_option) {
    setup.registry_location = CreateTableOptionValue(*location_option, "location");
  } else {
    setup.registry_location =
        LanceAllocateTableLocation(*RegistryCatalog(), RegistrySchema(), setup.registry_table_name);
  }
  ::hyleon::metadata::TableInfo existing_row;
  if (LanceRegistryLookupTable(*RegistryCatalog(), RegistrySchemaId(), setup.registry_table_name,
                               existing_row)) {
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      InvalidateTableDefaults();
      return false;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(setup.registry_table_name));
    }
    setup.registry_location = existing_row.location;
    setup.registry_replaces_row = true;
  } else {
    ::hyleon::metadata::TableInfo tombstone;
    if (LanceRegistryLookupDroppedTable(*RegistryCatalog(), RegistrySchemaId(),
                                        setup.registry_table_name, tombstone)) {
      if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
        InvalidateTableDefaults();
        return false;
      }
      if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
        ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                                  setup.registry_table_name);
      }
      setup.registry_location = tombstone.location;
      setup.registry_replaces_row = true;
    }
  }
  setup.dataset_path =
      LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location);
  for (auto& other : LanceRegistryListTables(*RegistryCatalog(), RegistrySchemaId())) {
    if (other.name == setup.registry_table_name) {
      continue;
    }
    if (LanceResolveRegistryLocation(RegistryCatalog()->location, other.location) ==
        setup.dataset_path) {
      throw CatalogException("Table \"%s\" already holds the dataset at %s", other.name,
                             setup.dataset_path);
    }
  }
  const LanceResolvedStorageOptions resolved(context, setup.dataset_path);
  setup.dataset_path = resolved.OpenPath();
  setup.option_keys = resolved.Keys();
  setup.option_values = resolved.Values();
  if (setup.registry_replaces_row) {
    InvalidateMaterializedTableEntry(context, *this, Identifier(setup.registry_table_name));
    if (LanceReplacementReusesDataset(context, setup.dataset_path)) {
      setup.replaced_dataset = true;
    } else {
      RemoveLanceDatasetAt(context, setup.dataset_path);
      LanceInvalidateColumnStatsForPath(setup.dataset_path);
    }
  }
  return true;
}
}  // namespace duckdb::hyleon::storage::lance::catalog
