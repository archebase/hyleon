#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/peg/ast/column_elements.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"

#include "duckdb/hyleon/auth/access_control.hpp"

#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
namespace duckdb::hyleon::auth {}
using namespace duckdb::hyleon::auth;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "statements_internal.hpp"

namespace duckdb::hyleon::storage::lance::catalog {
unique_ptr<GlobalTableFunctionState> HyleonRegisterTableInit(ClientContext& context,
                                                             TableFunctionInitInput& input);

struct HyleonAddPartitionBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string partition_name;
  int64_t lower = 0;
  int64_t upper = 0;
  string location;
};

unique_ptr<FunctionData> HyleonAddPartitionBind(ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonAddPartitionBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "catalog");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "schema");
  if (bind_data->catalog.empty() && !bind_data->schema.empty()) {
    LanceRegistryCatalog probe;
    if (TryReadLanceRegistryCatalog(context, bind_data->schema, probe)) {
      bind_data->catalog = bind_data->schema;
      bind_data->schema = kLanceDefaultSchema;
    }
  }
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "table");
  bind_data->partition_name = duckdb::hyleon::extension::ArgumentString(input, 3, "partition_name");
  if (!IsSafeLanceDatasetName(bind_data->partition_name)) {
    ThrowUnsafeLanceNameForStatement("partition", "ADD PARTITION", bind_data->partition_name);
  }
  bind_data->lower = duckdb::hyleon::extension::ArgumentBigInt(input, 4, "lower");
  bind_data->upper = duckdb::hyleon::extension::ArgumentBigInt(input, 5, "upper");
  bind_data->location = duckdb::hyleon::extension::ArgumentString(input, 6, "location");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonAddPartitionFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonAddPartitionBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Register);
  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);
  ::hyleon::metadata::TableInfo table;
  if (!LanceRegistryLookupTable(catalog, schema.id, bind_data->table, table)) {
    throw CatalogException("logical table '%s.%s' is not registered", bind_data->schema.c_str(),
                           bind_data->table.c_str());
  }
  ::hyleon::metadata::PartitionInfo partition;
  partition.table_id = table.id;
  partition.partition_name = bind_data->partition_name;
  partition.lower_bound = bind_data->lower;
  partition.upper_bound = bind_data->upper;
  partition.location = bind_data->location.empty()
                           ? table.location + "/__partitions/" + bind_data->partition_name
                           : bind_data->location;
  const auto path = LanceResolveRegistryLocation(catalog.location, partition.location);
  auto& duck_catalog = Catalog::GetCatalog(context, Identifier(catalog.name));
  auto entry = duck_catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(schema.name),
                                     Identifier(table.name), OnEntryNotFound::THROW_EXCEPTION);
  auto* lance_table = TryAsLanceTableEntry(*entry);
  if (lance_table == nullptr) {
    throw CatalogException("logical table is not a Lance table");
  }
  RequireLanceTableOwner(context, table.id, catalog.name, schema.name, bind_data->table,
                         "ALTER TABLE ... ADD PARTITION");
  vector<string> names;
  vector<LogicalType> types;
  for (const auto& column : lance_table->GetColumns().Logical()) {
    names.push_back(column.Name().GetIdentifierName());
    types.push_back(column.Type());
  }
  LanceWriterSink sink(std::move(names), std::move(types));
  sink.BuildSchema(context);
  const LanceResolvedStorageOptions resolved(context, path);
  sink.Open(context, resolved.OpenPath(), "create", resolved.Keys(), resolved.Values(),
            {nullptr, true, false}, {});
  if (sink.Finish() != 0) {
    throw IOException("failed to create hidden partition dataset" + LanceFormatErrorSuffix());
  }
  try {
    auto result = catalog.store->AddPartition(partition);
    output.data[0].SetValue(0, Value::BOOLEAN(result != ::hyleon::metadata::WriteResult::NotFound));
  } catch (...) {
    try {
      RemoveLanceDatasetAt(context, path);
    } catch (...) {
      DUCKDB_LOG_WARNING(context, "hyleon: failed to clean up orphan partition leaf %s", path);
    }
    throw;
  }
}

TableFunction HyleonInternalAddPartitionTableFunction() {
  return TableFunction(
      "__hyleon_add_partition_metadata",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
      HyleonAddPartitionFunc, HyleonAddPartitionBind, HyleonRegisterTableInit);
}

struct HyleonRegisterTableBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string location;
  string target_catalog;
  string target_schema;
  string target_table;
};

struct HyleonRegisterTableGlobalState final : public HyleonCatalogStatementState {
  [[nodiscard]] idx_t MaxThreads() const override {
    return 1;
  }
};

unique_ptr<FunctionData> HyleonRegisterTableBind([[maybe_unused]] ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRegisterTableBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->location = duckdb::hyleon::extension::ArgumentString(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

unique_ptr<GlobalTableFunctionState> HyleonRegisterTableInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<HyleonRegisterTableGlobalState>();
}

void HyleonRegisterTableFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRegisterTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Register);

  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);
  RequireLanceSchemaCreate(context, schema.id, catalog.name, schema.name,
                           "CREATE TABLE ... LOCATION");
  const int64_t owner_id = duckdb::hyleon::auth::CurrentRoleId(context).value_or(0);

  const auto path = LanceResolveRegistryLocation(catalog.location, bind_data->location);
  const LanceDatasetHandle dataset = LanceOpenPathDataset(context, path);
  if (!dataset) {
    throw IOException(
        "Cannot register %s as a table: it is not a Lance dataset this session can "
        "open" +
            LanceFormatErrorSuffix(),
        path);
  }

  ::hyleon::metadata::TableInfo existing;
  if (LanceRegistryLookupTable(catalog, schema.id, bind_data->table, existing)) {
    throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                               Identifier(bind_data->table));
  }
  ::hyleon::metadata::TableInfo tombstone;
  if (LanceRegistryLookupDroppedTable(catalog, schema.id, bind_data->table, tombstone)) {
    ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                              bind_data->table);
  }

  ::hyleon::metadata::TableInfo row;
  ::hyleon::metadata::RequireChanged(
      LanceRegistryCreateTable(catalog, schema.id, bind_data->table,
                               LanceRelativizeRegistryLocation(catalog.location, path), row,
                               owner_id),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Create, "table",
                                           bind_data->table});
  const int64_t dataset_version = LanceDatasetLatestVersion(context, path);
  catalog.store->RecordDatasetBaseline(row.id, dataset_version, path);
  LanceSyncTableIndexMetadataRow(context, row, dataset.Handle());
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, schema.name, bind_data->table});
}

struct HyleonRestoreTableBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string new_name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonRestoreTableBind([[maybe_unused]] ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRestoreTableBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->new_name = duckdb::hyleon::extension::ArgumentString(input, 3, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 4, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonRestoreTableFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRestoreTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Register);

  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);

  ::hyleon::metadata::TableInfo dropped;
  if (!LanceRegistryLookupDroppedTable(catalog, schema.id, bind_data->table, dropped)) {
    ::hyleon::metadata::TableInfo live;
    if (LanceRegistryLookupTable(catalog, schema.id, bind_data->table, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(bind_data->table));
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                         string());
  }
  RequireLanceTableOwner(context, dropped.id, catalog.name, schema.name, bind_data->table,
                         "RESTORE TABLE");
  EnsureNotPartiallyPurged(dropped.purge_started_at, "table", bind_data->table,
                           "PURGE TABLE " + bind_data->table);
  if (!LanceRegistryDatasetReadable(
          context, LanceResolveRegistryLocation(catalog.location, dropped.location))) {
    throw CatalogException(
        "Cannot restore table \"%s\": the dataset it recorded at \"%s\" can no longer be "
        "opened, so the table would come back without its data. Nothing was restored and the name "
        "stays dropped%s",
        bind_data->table, dropped.location,
        LanceSuccessText("", LanceErrorText(LanceConsumeLastError())));
  }

  const std::optional<string> new_name =
      bind_data->new_name.empty() ? std::nullopt : std::optional<string>(bind_data->new_name);
  const auto restored_name = new_name.value_or(bind_data->table);
  if (new_name.has_value() && *new_name != bind_data->table) {
    ::hyleon::metadata::TableInfo live;
    if (LanceRegistryLookupTable(catalog, schema.id, restored_name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(restored_name));
    }
  }

  ::hyleon::metadata::TableInfo row;
  switch (LanceRegistryRestoreTable(catalog, schema.id, bind_data->table, new_name, row)) {
    case ::hyleon::metadata::TableUpdateResult::Updated:
      break;
    case ::hyleon::metadata::TableUpdateResult::NameTaken:
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(restored_name));
    case ::hyleon::metadata::TableUpdateResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                           string());
    case ::hyleon::metadata::TableUpdateResult::VersionConflict:
      throw SerializationException(
          "Cannot restore table \"%s\": the row of its drop moved while this statement ran; "
          "run the statement again",
          bind_data->table);
  }
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, schema.name, row.name});
}

TableFunction HyleonInternalRegisterTableTableFunction() {
  return TableFunction(
      "__hyleon_register_table",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
      HyleonRegisterTableFunc, HyleonRegisterTableBind, HyleonRegisterTableInit);
}

TableFunction HyleonInternalRestoreTableTableFunction() {
  return TableFunction("__hyleon_restore_table",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                        LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonRestoreTableFunc, HyleonRestoreTableBind, HyleonRegisterTableInit);
}

void HyleonSetTableLocationFunc(ClientContext& context, TableFunctionInput& data,
                                DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRegisterTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  const auto catalog_name =
      bind_data->catalog.empty() ? LanceDefaultCatalogName(context) : bind_data->catalog;
  const auto schema_name =
      bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name) : bind_data->schema;
  const auto qname_text = ::hyleon::common::text::QuoteDoubleQuoted(catalog_name) + "." +
                          ::hyleon::common::text::QuoteDoubleQuoted(schema_name) + "." +
                          ::hyleon::common::text::QuoteDoubleQuoted(bind_data->table);
  auto* lance_table = TryResolveLanceTableEntry(context, qname_text);
  if (lance_table != nullptr) {
    lance_table->CheckCatalogWritable("ALTER TABLE ... SET LOCATION");
    RequireLanceTableOwner(context, lance_table->RegistryTableId(), catalog_name, schema_name,
                           bind_data->table, "ALTER TABLE ... SET LOCATION");
  }
  throw NotImplementedException(
      "Cannot move table \"%s\" to '%s': a table's location is where its dataset was created, and "
      "moving the dataset is a copy followed by a switch of the row, which this build does not do "
      "yet. Create the table at the location you want, or CREATE TABLE ... LOCATION a dataset that "
      "is already "
      "there",
      bind_data->table, bind_data->location);
}

TableFunction HyleonInternalSetTableLocationTableFunction() {
  return TableFunction(
      "__hyleon_set_table_location",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
      HyleonSetTableLocationFunc, HyleonRegisterTableBind, HyleonRegisterTableInit);
}

struct HyleonSwapTablesBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string target_catalog;
  string target_schema;
  string target_table;
};

void HyleonSwapTablesFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonSwapTablesBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog_name = ResolvedCatalogName(context, bind_data->catalog);

  const auto target_catalog_name =
      bind_data->target_catalog.empty() ? catalog_name : bind_data->target_catalog;
  if (target_catalog_name != catalog_name) {
    throw NotImplementedException(
        "Cannot swap a table of catalog \"%s\" with one of catalog \"%s\": a swap exchanges two "
        "names of one catalog. Moving a table to another catalog is ALTER TABLE ... SET SCHEMA",
        catalog_name, target_catalog_name);
  }
  const auto catalog =
      ResolveStatementCatalog(context, catalog_name, LanceCatalogCapability::Register);
  const auto first_schema = RequireRegistrySchema(
      catalog, bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name)
                                         : bind_data->schema);
  const auto second_schema = RequireRegistrySchema(
      catalog, bind_data->target_schema.empty() ? LanceDefaultSchemaName(context, catalog_name)
                                                : bind_data->target_schema);

  ::hyleon::metadata::TableInfo first;
  ::hyleon::metadata::TableInfo second;
  if (!LanceRegistryLookupTable(catalog, first_schema.id, bind_data->table, first) ||
      !LanceRegistryLookupTable(catalog, second_schema.id, bind_data->target_table, second)) {
    throw CatalogException(
        R"(Cannot swap "%s" with "%s": both tables have to be registered in catalog "%s")",
        bind_data->table, bind_data->target_table, catalog.name);
  }
  RequireLanceTableOwner(context, first.id, catalog.name, first_schema.name, first.name,
                         "ALTER TABLE ... SWAP WITH");
  RequireLanceTableOwner(context, second.id, catalog.name, second_schema.name, second.name,
                         "ALTER TABLE ... SWAP WITH");
  switch (LanceRegistryUpdateOutcome(
      LanceRegistrySwapTables(catalog, first.id, second.id, first.version, second.version),
      bind_data->table, "ALTER TABLE ... SWAP WITH")) {
    case ::hyleon::metadata::TableUpdateResult::Updated:
      break;
    default:
      throw CatalogException(
          R"(Cannot swap "%s" with "%s": both tables have to be registered in catalog "%s")",
          bind_data->table, bind_data->target_table, catalog.name);
  }
  DropMaterializedTableEntry(context, {catalog.name, first_schema.name, first.name});
  DropMaterializedTableEntry(context, {catalog.name, second_schema.name, second.name});
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, first_schema.name, second.name});
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, second_schema.name, first.name});
}

unique_ptr<FunctionData> HyleonSwapTablesBind([[maybe_unused]] ClientContext& context,
                                              TableFunctionBindInput& input,
                                              vector<LogicalType>& return_types,
                                              vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonSwapTablesBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->target_catalog = duckdb::hyleon::extension::ArgumentString(input, 3, "bind");
  bind_data->target_schema = duckdb::hyleon::extension::ArgumentString(input, 4, "bind");
  bind_data->target_table = duckdb::hyleon::extension::ArgumentString(input, 5, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

TableFunction HyleonInternalSwapTablesTableFunction() {
  return TableFunction("__hyleon_swap_tables",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                        LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                       HyleonSwapTablesFunc, HyleonSwapTablesBind, HyleonRegisterTableInit);
}

struct HyleonSetTableSchemaBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string target_catalog;
  string target_schema;
  string target_table;
};

unique_ptr<FunctionData> HyleonSetTableSchemaBind([[maybe_unused]] ClientContext& context,
                                                  TableFunctionBindInput& input,
                                                  vector<LogicalType>& return_types,
                                                  vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonSetTableSchemaBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->target_catalog = duckdb::hyleon::extension::ArgumentString(input, 3, "bind");
  bind_data->target_schema = duckdb::hyleon::extension::ArgumentString(input, 4, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonSetTableSchemaFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonSetTableSchemaBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog_name = ResolvedCatalogName(context, bind_data->catalog);
  const auto catalog =
      ResolveStatementCatalog(context, catalog_name, LanceCatalogCapability::Register);
  const auto source_name =
      bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name) : bind_data->schema;
  const auto source = RequireRegistrySchema(catalog, source_name);
  const auto target_catalog_name =
      bind_data->target_catalog.empty() ? catalog_name : bind_data->target_catalog;
  const auto target_catalog =
      RequireRegistryCatalog(context, target_catalog_name, LanceCatalogCapability::Rename);
  const auto target = RequireRegistrySchema(
      target_catalog, bind_data->target_schema.empty()
                          ? LanceDefaultSchemaName(context, target_catalog_name)
                          : bind_data->target_schema);

  ::hyleon::metadata::TableInfo row;
  if (!LanceRegistryLookupTable(catalog, source.id, bind_data->table, row)) {
    throw CatalogException(R"(Table "%s" is not registered in schema "%s")", bind_data->table,
                           source.name);
  }
  RequireLanceTableOwner(context, row.id, catalog.name, source.name, bind_data->table,
                         "ALTER TABLE ... SET SCHEMA");
  const auto new_location = catalog.catalog_id == target_catalog.catalog_id
                                ? row.location
                                : LanceResolveRegistryLocation(catalog.location, row.location);
  switch (LanceRegistryUpdateOutcome(
      LanceRegistryMoveTable(catalog, row.id, target.id, new_location, row.version),
      bind_data->table, "ALTER TABLE ... SET SCHEMA")) {
    case ::hyleon::metadata::TableUpdateResult::Updated:
      break;
    case ::hyleon::metadata::TableUpdateResult::NameTaken:
      throw CatalogException(R"(Schema "%s" already holds a table named "%s")", target.name,
                             bind_data->table);
    default:
      throw CatalogException(R"(Table "%s" is not registered in schema "%s")", bind_data->table,
                             source.name);
  }
  DropMaterializedTableEntry(context, {catalog.name, source.name, bind_data->table});
  InvalidateTableDefaultsAfterWrite(context, {target_catalog.name, target.name, bind_data->table});
}

TableFunction HyleonInternalSetTableSchemaTableFunction() {
  return TableFunction("__hyleon_set_table_schema",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                        LogicalType::VARCHAR, LogicalType::VARCHAR},
                       HyleonSetTableSchemaFunc, HyleonSetTableSchemaBind, HyleonRegisterTableInit);
}

struct HyleonPurgeTableBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonPurgeTableBind([[maybe_unused]] ClientContext& context,
                                              TableFunctionBindInput& input,
                                              vector<LogicalType>& return_types,
                                              vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonPurgeTableBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonPurgeTableFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonPurgeTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  const auto registry = ResolveLifecycleCatalog(context, bind_data->catalog);
  const auto schema_name = bind_data->schema.empty()
                               ? LanceDefaultSchemaName(context, registry.name)
                               : bind_data->schema;
  ::hyleon::metadata::SchemaInfo schema;
  if (!LanceRegistryFindSchema(registry, schema_name, schema)) {
    for (auto& candidate : LanceRegistryListDroppedSchemas(registry)) {
      if (candidate.name == schema_name) {
        schema = candidate;
        break;
      }
    }
  }
  if (schema.id == 0) {
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(schema_name),
                                         string());
  }

  ::hyleon::metadata::TableInfo dropped;
  if (!LanceRegistryLookupDroppedTable(registry, schema.id, bind_data->table, dropped)) {
    ::hyleon::metadata::TableInfo live;
    if (LanceRegistryLookupTable(registry, schema.id, bind_data->table, live)) {
      throw CatalogException(
          "Cannot purge table \"%s\": it is a live table. DROP TABLE records the tombstone a "
          "purge ends, and only what a drop left behind is a purge's to delete",
          bind_data->table);
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                         string());
  }
  RequireLanceTableOwner(context, dropped.id, registry.name, schema.name, bind_data->table,
                         "PURGE TABLE");

  const std::vector<SubtreeTableRow> rows{{dropped, schema.name, schema.location}};
  for (const auto& row : rows) {
    const auto path = SubtreeDatasetPath(registry.location, row);
    if (!path.empty()) {
      LanceInvalidateDatasetCacheForPath(context, path);
    }
  }
  EnsurePurgeDatasetsAreNotRoots(store, registry.location, rows, "table", bind_data->table);
  EnsureOtherObjectsDoNotNameDatasets(store, "table", bind_data->table, registry.location, rows);
  switch (LanceRegistryBeginPurgeTable(registry, schema.id, bind_data->table)) {
    case ::hyleon::metadata::WriteResult::Changed:
    case ::hyleon::metadata::WriteResult::Unchanged:
      break;
    case ::hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException(
          "Cannot purge table \"%s\": a live table holds the name, so the tombstone this purge "
          "ends is gone",
          bind_data->table);
    case ::hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                           string());
  }
  if (registry.storage == ::hyleon::metadata::CatalogStorage::Local && !registry.ReadOnly()) {
    RemoveSubtreeDatasets(context, registry.location, rows);
  }
  ::hyleon::metadata::RequireChanged(
      LanceRegistryPurgeTable(registry, schema.id, bind_data->table),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Purge, "table",
                                           bind_data->table});

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalPurgeTableTableFunction() {
  return TableFunction(
      "__hyleon_purge_table",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
      HyleonPurgeTableFunc, HyleonPurgeTableBind, HyleonCatalogStatementInit);
}

struct HyleonEnableMemWalBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
};

unique_ptr<FunctionData> HyleonEnableMemWalBind([[maybe_unused]] ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonEnableMemWalBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "catalog");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "schema");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "table");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonEnableMemWalFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonEnableMemWalBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  const auto catalog_name =
      bind_data->catalog.empty() ? LanceDefaultCatalogName(context) : bind_data->catalog;
  const auto schema_name =
      bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name) : bind_data->schema;
  const auto qname_text = ::hyleon::common::text::QuoteDoubleQuoted(catalog_name) + "." +
                          ::hyleon::common::text::QuoteDoubleQuoted(schema_name) + "." +
                          ::hyleon::common::text::QuoteDoubleQuoted(bind_data->table);
  auto* lance_table = TryResolveLanceTableEntry(context, qname_text);
  if (lance_table != nullptr) {
    lance_table->CheckCatalogWritable("ALTER TABLE ... ENABLE MEM_WAL");
    RequireLanceTableOwner(context, lance_table->RegistryTableId(), catalog_name, schema_name,
                           bind_data->table, "ALTER TABLE ... ENABLE MEM_WAL");
  }
  LanceEnableMemWalForTable(context, bind_data->catalog, bind_data->schema, bind_data->table);
}

TableFunction HyleonInternalEnableMemWalTableFunction() {
  return TableFunction("__hyleon_enable_mem_wal",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                       HyleonEnableMemWalFunc, HyleonEnableMemWalBind, HyleonRegisterTableInit);
}

}  // namespace duckdb::hyleon::storage::lance::catalog
