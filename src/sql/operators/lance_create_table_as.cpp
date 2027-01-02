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
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/registry.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/index/column_stats.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/io/storage_path.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/location/dataset_name.hpp"
#include "hyleon/storage/location/location_relative.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/delete.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/merge.hpp"
#include "hyleon/storage/transaction/update.hpp"
#include "hyleon/storage/transaction/write.hpp"
#include "hyleon/storage/transaction/writer_sink.hpp"
#include "storage/catalog/catalog_helpers.hpp"
#include "storage/catalog/catalog_state.hpp"
#include "storage/catalog/lance_catalog.hpp"
#include "storage/catalog/schema_entry.hpp"

#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

#include "hyleon/sql/operators/lance_create_table_as.hpp"

using namespace hyleon::storage;
using namespace ::hyleon::metadata;
using namespace ::duckdb;

namespace hyleon::storage {

PhysicalOperator& LanceCatalog::PlanRemoteCreateTableAs(
    ClientContext& context, PhysicalPlanGenerator& planner, LogicalCreateTable& op,
    PhysicalOperator& plan, CreateTableInfo& create_info, const string& data_storage_version) {
  const auto target = ResolveRestNamespaceTarget(context, *rest_ns);
  auto table_id =
      ResolveRestTableId(context, *rest_ns, target, create_info.GetTableName().GetIdentifierName());
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && table_id.exists) {
    return planner.Make<PhysicalEmptyResult>(op.types, op.estimated_cardinality);
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && table_id.exists) {
    ThrowLanceRelationExists(create_info.GetTableName().GetIdentifierName());
  }

  auto names = create_info.columns.GetColumnNames();
  auto types = create_info.columns.GetColumnTypes();
  string const mode = CreateTableModeFromConflict(create_info.on_conflict);
  auto& create_as = planner.Make<PhysicalLanceCreateTableAs>(
      op.types, *rest_ns, create_info.GetTableName().GetIdentifierName(), mode,
      data_storage_version, std::move(names), std::move(types), op.estimated_cardinality);
  create_as.children.push_back(plan);
  return create_as;
}

std::string RegistryLocationFromOption(CreateTableInfo& create_info, std::string fallback) {
  const auto location_option = create_info.options.find("location");
  if (location_option == create_info.options.end() || !location_option->second) {
    return fallback;
  }
  return CreateTableOptionValue(*location_option->second, "location");
}

LanceCreateTableAsOutcome ResolveRegistryTarget(ClientContext& context, LogicalCreateTable& op,
                                                CreateTableInfo& create_info,
                                                LanceCreateTableAsTarget& target,
                                                LanceSchemaEntry& lance_schema) {
  auto& registry = *lance_schema.RegistryCatalog();
  const auto& table_name = create_info.GetTableName().GetIdentifierName();
  target.registry_location = RegistryLocationFromOption(
      create_info, LanceAllocateTableLocation(registry, lance_schema.RegistrySchema(), table_name));
  target.dataset_path = LanceResolveRegistryLocation(registry.location, target.registry_location);
  ::hyleon::metadata::TableInfo existing_row;
  if (!LanceRegistryLookupTable(registry, lance_schema.RegistrySchemaId(), table_name,
                                existing_row)) {
    ::hyleon::metadata::TableInfo tombstone;
    if (!LanceRegistryLookupDroppedTable(registry, lance_schema.RegistrySchemaId(), table_name,
                                         tombstone)) {
      return LanceCreateTableAsOutcome::CONTINUE;
    }
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return LanceCreateTableAsOutcome::ReturnEmpty;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                                table_name);
    }
    existing_row = tombstone;
  } else {
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return LanceCreateTableAsOutcome::ReturnEmpty;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY, Identifier(table_name));
    }
  }
  target.registry_location = existing_row.location;
  target.registry_row_exists = true;
  target.dataset_path = LanceResolveRegistryLocation(registry.location, target.registry_location);
  InvalidateMaterializedTableEntry(context, op.schema, Identifier(table_name));
  if (LanceReplacementReusesDataset(
          context, LanceResolveRegistryLocation(registry.location, target.registry_location))) {
    target.prune_replaced_versions = true;
    return LanceCreateTableAsOutcome::CONTINUE;
  }
  RemoveLanceDatasetAt(context,
                       LanceResolveRegistryLocation(registry.location, target.registry_location));
  LanceInvalidateColumnStatsForPath(
      LanceResolveRegistryLocation(registry.location, target.registry_location));
  return LanceCreateTableAsOutcome::CONTINUE;
}

LanceCreateTableAsOutcome ResolveDirectoryTarget(
    ClientContext& context, LogicalCreateTable& op, CreateTableInfo& create_info,
    LanceCreateTableAsTarget& target, const LanceDirectoryNamespaceConfig& namespace_root,
    const string& table_name) {
  target.dataset_path =
      hyleon::storage::JoinStoragePath(namespace_root.root, LanceDatasetDirectoryName(table_name));
  const bool name_taken = DirectoryNamespaceTableExists(namespace_root, table_name);
  string presence_error;
  auto presence = LanceDatasetPresence::MISSING;
  if (name_taken) {
    presence =
        DirectoryNamespaceDatasetPresence(context, namespace_root, table_name, presence_error);
  }
  const bool replace_requested = create_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT;
  if (presence == LanceDatasetPresence::UNREADABLE && !replace_requested) {
    throw IOException(UnreadableLanceDatasetError(table_name, presence_error));
  }
  const bool exists = presence == LanceDatasetPresence::READABLE;
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && exists) {
    return LanceCreateTableAsOutcome::ReturnEmpty;
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && exists) {
    ThrowLanceRelationExists(table_name);
  }
  if (!name_taken || exists) {
    if (exists && replace_requested) {
      InvalidateMaterializedTableEntry(context, op.schema, Identifier(table_name));
      target.prune_replaced_versions = true;
    }
    return LanceCreateTableAsOutcome::CONTINUE;
  }
  InvalidateMaterializedTableEntry(context, op.schema, Identifier(table_name));
  if (presence == LanceDatasetPresence::MISSING) {
    RemoveLanceDatasetAt(context, target.dataset_path);
    LanceInvalidateColumnStatsForPath(target.dataset_path);
  } else {
    RemoveDirectoryNamespaceTable(context, namespace_root, {table_name, target.dataset_path});
  }
  return LanceCreateTableAsOutcome::CONTINUE;
}

LanceCreateTableAsOutcome LanceCatalog::PrepareCreateTableAsTarget(
    ClientContext& context, LogicalCreateTable& op, CreateTableInfo& create_info,
    LanceCreateTableAsTarget& target) {
  const auto& table_name = create_info.GetTableName().GetIdentifierName();
  if (!IsSafeLanceDatasetName(table_name)) {
    ThrowUnsafeLanceNameForStatement("dataset", "CREATE TABLE", table_name);
  }
  if (!directory_ns || directory_ns->root.empty()) {
    ThrowDirectoryNamespaceRootMissing();
  }
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(&op.schema);
  target.registry_backed = lance_schema != nullptr && lance_schema->IsRegistryBacked();
  auto target_ns = lance_schema != nullptr ? lance_schema->GetDirectoryNamespace() : nullptr;
  if (!target_ns || target_ns->root.empty()) {
    target_ns = directory_ns;
  }
  if (target.registry_backed) {
    return ResolveRegistryTarget(context, op, create_info, target, *lance_schema);
  }
  return ResolveDirectoryTarget(context, op, create_info, target, *target_ns, table_name);
}
}  // namespace hyleon::storage
