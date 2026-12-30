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
#include "hyleon/common/text/uri.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <system_error>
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

std::vector<SubtreeTableRow> SchemaTableRows(::hyleon::metadata::MetadataStore& store,
                                             int64_t schema_id, const string& schema_name,
                                             const string& schema_location) {
  std::vector<SubtreeTableRow> rows;
  for (auto& table : store.ListTables(schema_id)) {
    rows.push_back({table, schema_name, schema_location});
  }
  for (auto& table : store.ListDroppedTables(schema_id)) {
    rows.push_back({table, schema_name, schema_location});
  }
  return rows;
}

struct HyleonRestoreSchemaBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string new_name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonRestoreSchemaBind([[maybe_unused]] ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRestoreSchemaBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->new_name = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonRestoreSchemaFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRestoreSchemaBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  const auto registry = ResolveLifecycleCatalog(context, bind_data->catalog);
  duckdb::hyleon::auth::RequireSuperuser(context, "RESTORE SCHEMA");
  ::hyleon::metadata::SchemaInfo dropped;
  if (!LanceRegistryGetDeletedSchema(registry, registry.catalog_id, bind_data->schema, dropped)) {
    ::hyleon::metadata::SchemaInfo live;
    if (LanceRegistryFindSchema(registry, bind_data->schema, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY,
                                                 Identifier(bind_data->schema));
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                         string());
  }
  EnsureNotPartiallyPurged(dropped.purge_started_at, "schema", bind_data->schema,
                           "PURGE SCHEMA " + bind_data->schema);
  EnsureSubtreeDatasetsReadable(context, registry.location,
                                SchemaTableRows(store, dropped.id, dropped.name, dropped.location),
                                "schema", bind_data->schema);

  const std::optional<string> new_name =
      bind_data->new_name.empty() ? std::nullopt : std::optional<string>(bind_data->new_name);
  const auto restored_name = new_name.value_or(dropped.name);
  if (new_name.has_value() && *new_name != dropped.name) {
    ::hyleon::metadata::SchemaInfo live;
    if (LanceRegistryFindSchema(registry, restored_name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY,
                                                 Identifier(restored_name));
    }
  }

  ::hyleon::metadata::SchemaInfo restored;
  switch (LanceRegistryRestoreSchema(registry, registry.catalog_id, bind_data->schema, new_name,
                                     restored)) {
    case ::hyleon::metadata::WriteResult::Changed:
      break;
    case ::hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY,
                                                 Identifier(restored_name));
    case ::hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                           string());
    case ::hyleon::metadata::WriteResult::Unchanged:
      throw SerializationException(
          "Cannot restore schema \"%s\": the row of its drop moved while this statement ran; "
          "run the statement again",
          bind_data->schema);
  }
  if (!registry.ReadOnly()) {
    LanceRegistryMaterializeSchema(context, registry.name, restored);
  }

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalRestoreSchemaTableFunction() {
  return TableFunction(
      "__hyleon_restore_schema",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
      HyleonRestoreSchemaFunc, HyleonRestoreSchemaBind, HyleonCatalogStatementInit);
}

struct HyleonPurgeSchemaBindData final : public TableFunctionData {
  string catalog;
  string schema;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonPurgeSchemaBind([[maybe_unused]] ClientContext& context,
                                               TableFunctionBindInput& input,
                                               vector<LogicalType>& return_types,
                                               vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonPurgeSchemaBindData>();
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 2, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonPurgeSchemaFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonPurgeSchemaBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  const auto registry = ResolveLifecycleCatalog(context, bind_data->catalog);
  duckdb::hyleon::auth::RequireSuperuser(context, "PURGE SCHEMA");
  ::hyleon::metadata::SchemaInfo dropped;
  if (!LanceRegistryGetDeletedSchema(registry, registry.catalog_id, bind_data->schema, dropped)) {
    ::hyleon::metadata::SchemaInfo live;
    if (LanceRegistryFindSchema(registry, bind_data->schema, live)) {
      throw CatalogException(
          "Cannot purge schema \"%s\": it is a live schema. DROP SCHEMA records the tombstone a "
          "purge ends, and only what a drop left behind is a purge's to delete",
          bind_data->schema);
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                         string());
  }

  const auto rows = SchemaTableRows(store, dropped.id, dropped.name, dropped.location);
  EnsurePurgeDatasetsAreNotRoots(store, registry.location, rows, "schema", bind_data->schema);
  EnsureOtherObjectsDoNotNameDatasets(store, "schema", bind_data->schema, registry.location, rows);
  switch (LanceRegistryBeginPurgeSchema(registry, registry.catalog_id, bind_data->schema)) {
    case ::hyleon::metadata::WriteResult::Changed:
    case ::hyleon::metadata::WriteResult::Unchanged:
      break;
    case ::hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException(
          "Cannot purge schema \"%s\": a live schema holds the name, so the tombstone this "
          "purge ends is gone",
          bind_data->schema);
    case ::hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                           string());
  }
  if (registry.storage == ::hyleon::metadata::CatalogStorage::Local && !registry.ReadOnly()) {
    RemoveSubtreeDatasets(context, registry.location, rows);
    if (!::hyleon::common::text::UriHasScheme(registry.location)) {
      std::error_code error;
      std::filesystem::remove(NormalizeLanceStorageLocation(LanceResolveRegistryLocation(
                                  registry.location, dropped.location)),
                              error);
    }
  }
  ::hyleon::metadata::RequireChanged(
      LanceRegistryPurgeSchema(registry, registry.catalog_id, bind_data->schema),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Purge, "schema",
                                           bind_data->schema});

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalPurgeSchemaTableFunction() {
  return TableFunction("__hyleon_purge_schema",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonPurgeSchemaFunc, HyleonPurgeSchemaBind, HyleonCatalogStatementInit);
}

}  // namespace duckdb::hyleon::storage::lance::catalog

using namespace duckdb::hyleon::storage::lance::catalog;

namespace duckdb::hyleon::storage::lance {

void EnsureLanceOwnedDatasetsRemovable(ClientContext& context,
                                       ::hyleon::metadata::MetadataStore& store,
                                       const std::vector<OwnedLanceDataset>& datasets) {
  (void)context;
  std::map<int64_t, std::vector<SubtreeTableRow>> grouped;
  std::map<int64_t, string> locations;
  for (const auto& item : datasets) {
    grouped[item.catalog.id].push_back({item.table, item.schema.name, item.schema.location});
    locations[item.catalog.id] = item.catalog.location;
  }
  for (const auto& [catalog_id, rows] : grouped) {
    const auto& location = locations[catalog_id];
    EnsurePurgeDatasetsAreNotRoots(store, location, rows, "drop owned", "role");
    (void)EnsureOtherObjectsDoNotNameDatasets(store, "drop owned", "role", location, rows);
  }
}

void RemoveLanceOwnedDatasets(ClientContext& context,
                              const std::vector<OwnedLanceDataset>& datasets) {
  std::map<int64_t, std::vector<SubtreeTableRow>> grouped;
  std::map<int64_t, ::hyleon::metadata::CatalogInfo> catalogs;
  for (const auto& item : datasets) {
    grouped[item.catalog.id].push_back({item.table, item.schema.name, item.schema.location});
    catalogs[item.catalog.id] = item.catalog;
  }
  for (const auto& [catalog_id, rows] : grouped) {
    const auto& catalog = catalogs[catalog_id];
    for (const auto& row : rows) {
      const auto path = SubtreeDatasetPath(catalog.location, row);
      if (!path.empty()) {
        LanceInvalidateDatasetCacheForPath(context, path);
        LanceInvalidateColumnStatsForPath(path);
      }
    }
    if (catalog.storage == ::hyleon::metadata::CatalogStorage::Local && !catalog.ReadOnly()) {
      RemoveSubtreeDatasets(context, catalog.location, rows);
    }
  }
}

}  // namespace duckdb::hyleon::storage::lance
