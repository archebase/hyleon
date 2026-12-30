#include "duckdb/catalog/catalog.hpp"
#include "catalog_attach.hpp"
#include "catalog_helpers.hpp"
#include "catalog_state.hpp"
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
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "lance_catalog.hpp"
#include "schema_entry.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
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

LanceCatalog::LanceCatalog(AttachedDatabase& db,
                           shared_ptr<LanceDirectoryNamespaceConfig> directory_ns,
                           shared_ptr<LanceRestNamespaceConfig> rest_ns, bool read_only,
                           shared_ptr<LanceRegistryCatalog> registry, string read_only_reason)
    : DuckCatalog(db),
      directory_ns(std::move(directory_ns)),
      rest_ns(std::move(rest_ns)),
      read_only(read_only),
      read_only_reason(std::move(read_only_reason)),
      registry(std::move(registry)) {}

bool LanceCatalog::IsRemoteNamespace() const {
  return rest_ns != nullptr;
}

string LanceCatalog::ReadOnlyRefusal(const string& operation) const {
  return StringUtil::Format("Cannot execute %s: %s", operation, read_only_reason);
}

bool LanceCatalog::IsReadOnly() const {
  return read_only;
}

void LanceCatalog::CheckWritable(const string& operation) const {
  if (read_only) {
    throw PermissionException(ReadOnlyRefusal(operation));
  }
}

bool LanceCatalog::OwnsDatasetPath(const string& path) const {
  if (!directory_ns || directory_ns->root.empty()) {
    return false;
  }
  const auto& root = directory_ns->root;
  string relative;
  if (!LanceLocationStripsRoot(root, path, relative)) {
    return false;
  }
  return LanceLocationIsDatasetAtDepth(relative, 2);
}

ErrorData LanceCatalog::SupportsCreateTable(BoundCreateTableInfo& info) {
  if (read_only) {
    return {ExceptionType::PERMISSION, ReadOnlyRefusal("CREATE TABLE")};
  }
  auto& base = info.Base().Cast<CreateTableInfo>();
  if (base.partition_keys.size() > 1) {
    return {ExceptionType::NOT_IMPLEMENTED,
            "only one partition column is supported for RANGE partitioned "
            "tables"};
  }
  if (!base.partition_keys.empty()) {
    if (base.partition_keys[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
      return {ExceptionType::INVALID_INPUT, "partition key must be a column reference"};
    }
    const auto& column = base.partition_keys[0]->Cast<ColumnRefExpression>();
    if (column.ColumnNames().empty() ||
        !base.columns.ColumnExists(Identifier(column.ColumnNames().back()))) {
      return {ExceptionType::BINDER, "partition key column does not exist"};
    }
    const auto& definition = base.columns.GetColumn(Identifier(column.ColumnNames().back()));
    if (!definition.Type().IsIntegral()) {
      return {ExceptionType::NOT_IMPLEMENTED,
              "only integral columns are supported as RANGE partition keys"};
    }
  }
  if (!base.sort_keys.empty()) {
    return {ExceptionType::CATALOG,
            StringUtil::Format("SORTED BY is not supported for tables in a %s "
                               "catalog",
                               GetCatalogType())};
  }
  for (auto& entry : base.options) {
    if (::hyleon::common::text::EqualFold(entry.first, "location")) {
      if (registry) {
        continue;
      }
      return {ExceptionType::CATALOG,
              "location is only supported for a catalog registered by CREATE "
              "DATABASE, "
              "where a table is the row that records it"};
    }
    if (!::hyleon::common::text::EqualFold(entry.first, "data_storage_version")) {
      return {ExceptionType::CATALOG,
              "Only data_storage_version and location are supported in WITH "
              "clause for Lance tables"};
    }
  }
  return {};
}

PhysicalOperator& LanceCatalog::PlanUpdate(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalUpdate& op) {
  if (TryAsLanceTableEntry(op.table) != nullptr) {
    CheckWritable("UPDATE");
    return PlanLanceUpdateOverwrite(context, planner, op);
  }
  return Catalog::PlanUpdate(context, planner, op);
}

PhysicalOperator& LanceCatalog::PlanInsert(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalInsert& op, optional_ptr<PhysicalOperator> plan) {
  if (TryAsLanceTableEntry(op.table) != nullptr) {
    CheckWritable("INSERT");
    return PlanLanceInsertAppend(context, planner, op, plan);
  }
  return DuckCatalog::PlanInsert(context, planner, op, plan);
}

PhysicalOperator& LanceCatalog::PlanMergeInto(ClientContext& context,
                                              PhysicalPlanGenerator& planner, LogicalMergeInto& op,
                                              PhysicalOperator& plan) {
  if (TryAsLanceTableEntry(op.table) != nullptr) {
    CheckWritable("MERGE");
    return PlanLanceMergeInto(context, planner, op, plan);
  }
  return DuckCatalog::PlanMergeInto(context, planner, op, plan);
}

PhysicalOperator& LanceCatalog::PlanCreateTableAs(ClientContext& context,
                                                  PhysicalPlanGenerator& planner,
                                                  LogicalCreateTable& op, PhysicalOperator& plan) {
  CheckWritable("CREATE TABLE AS");
  const auto catalog_name = GetName().GetIdentifierName();
  const auto schema_name = op.schema.name.GetIdentifierName();
  auto* lance_target_schema = dynamic_cast<LanceSchemaEntry*>(&op.schema);
  const int64_t schema_id =
      lance_target_schema != nullptr && lance_target_schema->IsRegistryBacked()
          ? lance_target_schema->RegistrySchemaId()
          : ResolveLanceMetadataSchemaId(context, catalog_name, schema_name);
  RequireLanceSchemaCreate(context, schema_id, catalog_name, schema_name, "CREATE TABLE AS");
  if (!registry) {
    CheckLanceStatementIsAutoCommit(context);
  }
  auto& create_info = op.info->Base();
  auto data_storage_version = GetCreateTableDataStorageVersionOption(create_info);
  if (create_info.temporary) {
    throw NotImplementedException("Lance ATTACH TYPE LANCE does not support TEMPORARY tables");
  }
  if (rest_ns) {
    return PlanRemoteCreateTableAs(context, planner, op, plan, create_info, data_storage_version);
  }
  const auto& table_name = create_info.GetTableName().GetIdentifierName();
  if (registry && !context.transaction.IsAutoCommit()) {
    auto* target_schema = dynamic_cast<LanceSchemaEntry*>(&op.schema);
    if (target_schema != nullptr && target_schema->IsRegistryBacked() &&
        target_schema->RegistryCatalog() != nullptr) {
      ::hyleon::metadata::TableInfo existing_row;
      ::hyleon::metadata::TableInfo tombstone;
      if (LanceRegistryLookupTable(*target_schema->RegistryCatalog(),
                                   target_schema->RegistrySchemaId(), table_name, existing_row) ||
          LanceRegistryLookupDroppedTable(*target_schema->RegistryCatalog(),
                                          target_schema->RegistrySchemaId(), table_name,
                                          tombstone)) {
        CheckLanceStatementIsAutoCommit(context);
      }
    }
  }
  LanceCreateTableAsTarget target;
  if (PrepareCreateTableAsTarget(context, op, create_info, target) ==
      LanceCreateTableAsOutcome::ReturnEmpty) {
    return planner.Make<PhysicalEmptyResult>(op.types, op.estimated_cardinality);
  }

  auto copy_info = BuildLanceCreateTableAsCopyInfo(target, create_info, data_storage_version);

  auto& system_catalog = Catalog::GetSystemCatalog(context);
  auto entry = system_catalog.GetEntry(context, CatalogType::COPY_FUNCTION_ENTRY, DEFAULT_SCHEMA,
                                       "lance", OnEntryNotFound::THROW_EXCEPTION);
  auto& copy_function = entry->Cast<CopyFunctionCatalogEntry>().function;

  if (copy_function.copy_to_bind == nullptr) {
    throw NotImplementedException("COPY TO is not supported for FORMAT \"lance\"");
  }

  auto names = create_info.columns.GetColumnNames();
  vector<Identifier> copy_names;
  copy_names.reserve(names.size());
  for (auto& name : names) {
    copy_names.emplace_back(name);
  }
  auto types = create_info.columns.GetColumnTypes();
  CopyFunctionBindInput bind_input(copy_info);
  auto bind_data = copy_function.copy_to_bind(context, bind_input, copy_names, types);
  if (target.prune_replaced_versions) {
    LanceWritePruneReplacedVersions(*bind_data);
  }
  if (!target.registry_backed) {
    LanceWriteUnregisterReplacedTable(*bind_data, {GetName().GetIdentifierName(),
                                                   op.schema.name.GetIdentifierName(), table_name});
  }
  LanceWriteCreatedTable(
      *bind_data, {GetName().GetIdentifierName(), op.schema.name.GetIdentifierName(), table_name},
      target.registry_location, target.registry_row_exists);

  bool const preserve_insertion_order =
      PhysicalPlanGenerator::PreserveInsertionOrder(context, plan);
  bool const supports_batch_index = PhysicalPlanGenerator::UseBatchIndex(context, plan);
  auto execution_mode = CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
  if (copy_function.execution_mode != nullptr) {
    execution_mode = copy_function.execution_mode(preserve_insertion_order, supports_batch_index);
  }

  if (execution_mode == CopyFunctionExecutionMode::BATCH_COPY_TO_FILE) {
    auto& copy = planner.Make<PhysicalBatchCopyToFile>(
        op.types, copy_function, std::move(bind_data), op.estimated_cardinality);
    auto& cast_copy = copy.Cast<PhysicalBatchCopyToFile>();
    cast_copy.file_path = target.dataset_path;
    cast_copy.use_tmp_file = false;
    cast_copy.return_type = CopyFunctionReturnType::CHANGED_ROWS;
    cast_copy.write_empty_file = true;
    cast_copy.children.push_back(plan);
    return copy;
  }

  auto& copy = planner.Make<PhysicalCopyToFile>(op.types, copy_function, std::move(bind_data),
                                                op.estimated_cardinality);
  auto& cast_copy = copy.Cast<PhysicalCopyToFile>();
  cast_copy.file_path = target.dataset_path;
  cast_copy.use_tmp_file = false;
  cast_copy.filename_pattern = FilenamePattern();
  cast_copy.file_extension = "";
  cast_copy.overwrite_mode = CopyOverwriteMode::COPY_ERROR_ON_CONFLICT;
  cast_copy.return_type = CopyFunctionReturnType::CHANGED_ROWS;
  cast_copy.per_thread_output = false;
  cast_copy.file_size_bytes = optional_idx();

  cast_copy.write_empty_file = true;
  cast_copy.partition_output = false;
  cast_copy.write_partition_columns = false;
  cast_copy.hive_file_pattern = false;
  cast_copy.partition_columns.clear();
  cast_copy.names.clear();
  for (auto& name : names) {
    cast_copy.names.emplace_back(name);
  }
  cast_copy.expected_types = types;
  cast_copy.parallel = execution_mode == CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
  cast_copy.children.push_back(plan);
  return copy;
}

PhysicalOperator& LanceCatalog::PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalDelete& op) {
  if (TryAsLanceTableEntry(op.table) != nullptr) {
    CheckWritable("DELETE");
    return PlanLanceDelete(context, planner, op);
  }
  return Catalog::PlanDelete(context, planner, op);
}

optional_ptr<CatalogEntry> LanceCatalog::CreateSchema(CatalogTransaction transaction,
                                                      CreateSchemaInfo& info) {
  if (info.IsNested() || info.internal || !directory_ns) {
    return DuckCatalog::CreateSchema(transaction, info);
  }
  const string& schema_name = info.SchemaName().GetIdentifierName();
  if (!IsSafeLanceDatasetName(schema_name)) {
    ThrowUnsafeLanceName("schema", schema_name);
  }
  CheckWritable("CREATE SCHEMA");
  const auto catalog_name = GetName().GetIdentifierName();
  const int64_t catalog_id =
      registry ? registry->catalog_id
               : ResolveLanceMetadataCatalogId(transaction.GetContext(), catalog_name);
  RequireLanceCatalogCreate(transaction.GetContext(), catalog_id, catalog_name, "CREATE SCHEMA");
  if (info.SchemaName().GetIdentifierName() == kLanceDefaultSchema) {
    if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return nullptr;
    }
    throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
  }
  if (registry) {
    const auto existing = GetSchemaCatalogSet().GetEntry(transaction, info.SchemaName());
    if (existing) {
      if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
        return nullptr;
      }
      if (info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT) {
        throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
      }
      return existing;
    }
    const auto& schema_name = info.SchemaName().GetIdentifierName();
    ::hyleon::metadata::SchemaInfo existing_row;
    if (LanceRegistryFindSchema(*registry, schema_name, existing_row)) {
      if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
        return nullptr;
      }
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
    }
    ::hyleon::metadata::SchemaInfo tombstone;
    if (LanceRegistryGetDeletedSchema(*registry, registry->catalog_id, schema_name, tombstone)) {
      ThrowLanceTombstoneExists("schema", "records the schema and its tables", schema_name);
    }
    ::hyleon::metadata::SchemaInfo row;
    row.id = LanceRecordDdlCreateSchema(transaction.GetContext(), *this, *registry->store,
                                        registry->catalog_id, schema_name, schema_name);
    row.catalog_id = registry->catalog_id;
    row.name = schema_name;
    row.location = schema_name;
    row.deleted = false;
    CreateSchemaDirectory(row.location);
    auto ns = MakeSchemaDirectoryNamespace(directory_ns, row.location);
    auto entry = make_uniq<LanceSchemaEntry>(*this, info, std::move(ns), nullptr);
    auto* entry_ptr = entry.get();
    LogicalDependencyList const dependencies;
    if (!GetSchemaCatalogSet().CreateEntry(transaction, info.SchemaName(), std::move(entry),
                                           dependencies)) {
      if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
        return nullptr;
      }
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
    }
    AttachRegistryGenerator(transaction.GetContext(), *entry_ptr, row);
    RecordPendingEntry<PendingSchemaCreate>(TransactionId(transaction.GetContext(), *this),
                                            {schema_name, entry_ptr});
    return entry_ptr;
  }
  CheckLanceStatementIsAutoCommit(transaction.GetContext());
  CreateSchemaDirectory(info.SchemaName().GetIdentifierName());
  auto created = CreateDirectorySchema(info.SchemaName(), false);
  if (created) {
    return created;
  }
  switch (info.on_conflict) {
    case OnCreateConflict::ERROR_ON_CONFLICT:
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
    case OnCreateConflict::IGNORE_ON_CONFLICT:
      return nullptr;
    default:
      return GetSchemaCatalogSet().GetEntry(transaction, info.SchemaName());
  }
}

optional_ptr<SchemaCatalogEntry> LanceCatalog::LookupSchema(CatalogTransaction transaction,
                                                            const EntryLookupInfo& schema_lookup,
                                                            OnEntryNotFound if_not_found) {
  if (registry && (registry->store != nullptr) && transaction.transaction != nullptr &&
      transaction.context != nullptr &&
      registry->store->Backend() == ::hyleon::metadata::MetadataBackend::Postgres) {
    auto& context = transaction.GetContext();
    const auto txid = transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
    const string& name = schema_lookup.GetEntryName();
    if (AnyPendingEntry<PendingSchemaDrop>(txid, LookupSchemaName(name))) {
      if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
        throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(name), string());
      }
      return nullptr;
    }
    if (auto* created = FindPendingEntry<PendingSchemaCreate>(txid, LookupSchemaName(name))) {
      return created;
    }
    const auto snapshot_tsn = LanceEnsureTransactionSnapshot(context, *this, *registry->store);
    {
      lock_guard<mutex> const guard(snapshot_schema_lock);
      auto cached = snapshot_schemas.find(name);
      if (cached != snapshot_schemas.end() && cached->second.first == snapshot_tsn) {
        return LookupRegistrySchemaAtSnapshot(context, cached->second.second);
      }
    }
    ::hyleon::metadata::SchemaInfo row;
    if (!registry->store->LookupCatalogSchema(registry->catalog_id, name, snapshot_tsn, row)) {
      if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
        throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(name), string());
      }
      return nullptr;
    }
    {
      lock_guard<mutex> const guard(snapshot_schema_lock);
      if (snapshot_schemas.size() > 1024) {
        snapshot_schemas.clear();
      }
      snapshot_schemas[name] = {snapshot_tsn, row};
    }
    return LookupRegistrySchemaAtSnapshot(context, row);
  }
  if (transaction.transaction != nullptr && transaction.context != nullptr &&
      !transaction.context->transaction.IsAutoCommit()) {
    const auto txid = transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
    const string& lookup_name = schema_lookup.GetEntryName();
    if (AnyPendingEntry<PendingSchemaDrop>(txid, LookupSchemaName(lookup_name))) {
      if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
        throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(lookup_name),
                                             string());
      }
      return nullptr;
    }
  }
  auto found = DuckCatalog::LookupSchema(transaction, schema_lookup, OnEntryNotFound::RETURN_NULL);
  if (found) {
    return found;
  }
  const string& name = schema_lookup.GetEntryName();
  if (!registry && !read_only && !name.empty() && SchemaDirectoryExists(name)) {
    auto created = CreateDirectorySchema(Identifier(name), false);
    if (created) {
      return &created->Cast<SchemaCatalogEntry>();
    }
  }
  if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(name), string());
  }
  return nullptr;
}

void LanceCatalog::DropSchema(ClientContext& context, DropInfo& info) {
  const auto& name = info.GetQualifiedName().Name();
  if (name.GetIdentifierName() == kLanceDefaultSchema) {
    throw CatalogException("Cannot drop the default schema \"%s\"", name.GetIdentifierName());
  }
  if (info.cascade) {
    throw NotImplementedException(
        "DROP SCHEMA does not take CASCADE: it always tombstones the schema "
        "and every table in "
        "it, keeping the datasets. Use PURGE SCHEMA to delete the datasets a "
        "drop left behind");
  }
  CheckWritable("DROP SCHEMA");
  duckdb::hyleon::auth::RequireSuperuser(context, "DROP SCHEMA");
  if (registry) {
    const auto& schema_name = name.GetIdentifierName();
    ::hyleon::metadata::SchemaInfo row;
    if (!LanceRegistryFindSchema(*registry, schema_name, row)) {
      if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
        throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, name, string());
      }
      return;
    }
    LanceRecordDdlDropSchema(context, *this, *registry->store, registry->catalog_id, row.id,
                             schema_name);
    RecordPendingEntry<PendingSchemaDrop>(TransactionId(context, *this), {this, schema_name});
    RemoveDirectorySchema(schema_name);
    return;
  }
  CheckLanceStatementIsAutoCommit(context);
  auto transaction = CatalogTransaction::GetSystemTransaction(GetDatabase());
  auto existing_entry = GetSchemaCatalogSet().GetEntry(transaction, name);
  if (!DropMaterializedEntry(GetSchemaCatalogSet(), transaction, name, info.cascade,
                             info.allow_drop_internal, existing_entry)) {
    if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
      throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, name, string());
    }
    return;
  }
  RemoveDirectorySchema(name.GetIdentifierName());
  if (!IsReadOnly()) {
    UnregisterSchema(context, {GetName().GetIdentifierName(), name.GetIdentifierName(), string()});
  }
}

void LanceCatalog::DiscoverDirectorySchemas(ClientContext& context) {
  if (!directory_ns || registry) {
    return;
  }
  unordered_set<string> discovered;
  for (auto& entry : ListLanceLocation(context, directory_ns->root)) {
    if (!entry.is_directory) {
      continue;
    }
    if (IsLanceDatasetDirectoryName(entry.name)) {
      continue;
    }
    if (!IsSafeLanceDatasetName(entry.name)) {
      continue;
    }
    if (!discovered.insert(::hyleon::common::text::FoldAscii(entry.name)).second) {
      continue;
    }
    CreateDirectorySchema(Identifier(entry.name), false);
  }
}

optional<Identifier> LanceCatalog::GetDefaultSchema() const {
  return Identifier(kLanceDefaultSchema);
}

void LanceCatalog::Initialize(bool load_builtin) {
  if (initialized) {
    return;
  }
  DuckCatalog::Initialize(load_builtin);
  initialized = true;
}

void LanceCatalog::ReplaceDefaultSchemaWithLanceSchema(CatalogTransaction transaction) {
  auto& schemas = GetSchemaCatalogSet();
  (void)schemas.DropEntry(transaction, DEFAULT_SCHEMA, true, true);

  CreateSchemaInfo info;
  info.SetSchema(kLanceDefaultSchema);
  info.internal = false;
  info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;

  LogicalDependencyList const dependencies;
  auto entry = make_uniq<LanceSchemaEntry>(*this, info, directory_ns, rest_ns);
  if (!schemas.CreateEntry(transaction, info.SchemaName(), std::move(entry), dependencies)) {
    throw InternalException("Failed to replace Lance schema entry");
  }
}

optional_ptr<CatalogEntry> LanceCatalog::CreateRegistrySchema(
    ClientContext& context, const ::hyleon::metadata::SchemaInfo& row) {
  if (!registry) {
    throw InternalException("Lance registry catalog is missing");
  }
  auto ns = MakeSchemaDirectoryNamespace(directory_ns, row.location);
  const Identifier name(row.name);
  auto transaction = CatalogTransaction::GetSystemTransaction(GetDatabase());
  auto existing = GetSchemaCatalogSet().GetEntry(transaction, name);
  if (existing) {
    auto* schema_entry = dynamic_cast<LanceSchemaEntry*>(existing.get());
    if (schema_entry != nullptr) {
      AttachRegistryGenerator(context, *schema_entry, row);
    }
    return existing;
  }
  CreateSchemaInfo info;
  info.SetSchema(name);
  info.internal = false;
  auto entry = make_uniq<LanceSchemaEntry>(*this, info, std::move(ns), nullptr);
  auto* entry_ptr = entry.get();
  LogicalDependencyList const dependencies;
  if (!GetSchemaCatalogSet().CreateEntry(transaction, name, std::move(entry), dependencies)) {
    return nullptr;
  }
  AttachRegistryGenerator(context, *entry_ptr, row);
  return entry_ptr;
}

void LanceCatalog::AttachRegistryGenerator(ClientContext& context, LanceSchemaEntry& schema_entry,
                                           const ::hyleon::metadata::SchemaInfo& row) {
  (void)context;
  schema_entry.SetRegistry(registry, row);
  auto& table_set = schema_entry.GetCatalogSet(CatalogType::TABLE_ENTRY);
  auto generator = CreateLanceRegistryDefaultGenerator(*this, schema_entry, registry, row.id);
  auto* generator_ptr = generator.get();
  table_set.SetDefaultGenerator(std::move(generator));
  schema_entry.SetTableDefaultGenerator(generator_ptr);
}

optional_ptr<CatalogEntry> LanceCatalog::CreateDirectorySchema(const Identifier& name,
                                                               bool internal) {
  const string& schema_name = name.GetIdentifierName();
  if (!IsSafeLanceDatasetName(schema_name)) {
    ThrowUnsafeLanceName("schema", schema_name);
  }
  auto ns = MakeSchemaDirectoryNamespace(directory_ns, schema_name);
  if (read_only) {
    CaptureDirectoryNamespaceNames(nullptr, *ns);
  }

  CreateSchemaInfo info;
  info.SetSchema(name);
  info.internal = internal;
  auto entry = make_uniq<LanceSchemaEntry>(*this, info, ns, nullptr);
  auto* entry_ptr = entry.get();

  LogicalDependencyList const dependencies;
  auto transaction = CatalogTransaction::GetSystemTransaction(GetDatabase());
  if (!GetSchemaCatalogSet().CreateEntry(transaction, name, std::move(entry), dependencies)) {
    return nullptr;
  }
  auto& duck_schema = entry_ptr->Cast<DuckSchemaEntry>();
  auto& table_set = duck_schema.GetCatalogSet(CatalogType::TABLE_ENTRY);
  auto generator = CreateLanceDirectoryDefaultGenerator(*this, *entry_ptr, std::move(ns));
  auto* generator_ptr = generator.get();
  table_set.SetDefaultGenerator(std::move(generator));
  entry_ptr->SetTableDefaultGenerator(generator_ptr);
  return entry_ptr;
}

bool LanceCatalog::SupportsSchemaDirectories() const {
  return directory_ns && !::hyleon::common::text::UriHasScheme(directory_ns->root);
}

void LanceCatalog::CreateSchemaDirectory(const string& schema_name) {
  if (!SupportsSchemaDirectories()) {
    return;
  }
  std::error_code error;
  std::filesystem::create_directories(
      duckdb::hyleon::storage::JoinStoragePath(directory_ns->root, schema_name), error);
}

bool LanceCatalog::SchemaDirectoryExists(const string& schema_name) {
  if (!SupportsSchemaDirectories()) {
    return false;
  }
  std::error_code error;
  return std::filesystem::is_directory(
      duckdb::hyleon::storage::JoinStoragePath(directory_ns->root, schema_name), error);
}

void LanceCatalog::RemoveDirectorySchema(const string& schema_name) {
  if (!SupportsSchemaDirectories()) {
    return;
  }
  const string directory =
      duckdb::hyleon::storage::JoinStoragePath(directory_ns->root, schema_name);
  std::error_code error;
  if (std::filesystem::is_directory(directory, error) &&
      std::filesystem::is_empty(directory, error)) {
    std::filesystem::remove(directory, error);
  }
}

optional_ptr<SchemaCatalogEntry> LanceCatalog::LookupRegistrySchemaAtSnapshot(
    ClientContext& context, const ::hyleon::metadata::SchemaInfo& row) {
  {
    lock_guard<mutex> const guard(versioned_schema_lock);
    auto found = versioned_schemas.find(row.id);
    if (found != versioned_schemas.end()) {
      return found->second.get();
    }
  }
  auto ns = MakeSchemaDirectoryNamespace(directory_ns, row.location);
  CreateSchemaInfo info;
  info.SetSchema(Identifier(row.name));
  info.internal = false;
  auto entry = make_uniq<LanceSchemaEntry>(*this, info, std::move(ns), nullptr);
  auto* ptr = entry.get();
  ptr->SetRegistry(registry, row);
  AttachRegistryGenerator(context, *ptr, row);
  lock_guard<mutex> const guard(versioned_schema_lock);
  auto inserted = versioned_schemas.emplace(row.id, std::move(entry));
  return inserted.first->second.get();
}

void LanceCatalog::ScanSchemas(ClientContext& context,
                               std::function<void(SchemaCatalogEntry&)> callback) {
  if (!registry || (registry->store == nullptr) ||
      registry->store->Backend() != ::hyleon::metadata::MetadataBackend::Postgres) {
    DuckCatalog::ScanSchemas(context, callback);
    return;
  }
  const auto txid = TransactionId(context, *this);
  const auto snapshot_tsn = LanceEnsureTransactionSnapshot(context, *this, *registry->store);
  vector<::hyleon::metadata::SchemaInfo> rows;
  registry->store->ListCatalogSchemas(registry->catalog_id, snapshot_tsn, rows);
  for (auto& row : rows) {
    if (AnyPendingEntry<PendingSchemaDrop>(txid, LookupSchemaName(row.name))) {
      continue;
    }
    auto entry = LookupRegistrySchemaAtSnapshot(context, row);
    if (entry) {
      callback(*entry);
    }
  }
  for (auto* entry : ListPendingEntries<PendingSchemaCreate>(txid, PendingSchemaLookup{})) {
    callback(*entry);
  }
}

PhysicalOperator& LanceCatalog::PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalDelete& op, PhysicalOperator& plan) {
  auto* lance_table = TryAsLanceTableEntry(op.table);
  if (lance_table == nullptr) {
    return DuckCatalog::PlanDelete(context, planner, op, plan);
  }
  CheckWritable("DELETE");
  return PlanLanceDelete(context, planner, op, &plan);
}
}  // namespace duckdb::hyleon::storage::lance::catalog
