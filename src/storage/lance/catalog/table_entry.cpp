#include <array>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/comment_on_column_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression.hpp"

#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/operators/lance/scan_function.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/metadata/metadata_store.hpp"

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;

namespace duckdb::hyleon::storage::lance::catalog {

namespace {

string PartitionColumnFromKeys(const CreateTableInfo& info) {
  if (info.partition_keys.size() != 1 ||
      info.partition_keys[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
    return {};
  }
  const auto& ref = info.partition_keys[0]->Cast<ColumnRefExpression>();
  if (ref.ColumnNames().empty()) {
    return {};
  }
  return ref.ColumnNames().back().GetIdentifierName();
}

}

LanceTableEntry::LanceTableEntry(Catalog& catalog, SchemaCatalogEntry& schema,
                                 CreateTableInfo& info, string dataset_uri)
    : TableCatalogEntry(catalog, schema, info),
      dataset_uri(std::move(dataset_uri)),
      columns(std::move(info.columns)) {
  partition_column = PartitionColumnFromKeys(info);
}

namespace {

string LanceNamespaceDisplayUri(const LanceNamespaceTableConfig& config) {
  if (!config.display_uri.empty()) {
    return config.display_uri;
  }
  if (config.IsDirectory()) {
    return ::hyleon::common::text::JoinUrlPath(config.root, config.table_id);
  }
  return ::hyleon::common::text::JoinUrlPath(config.endpoint_options.endpoint, config.table_id);
}

unique_ptr<LanceTableEntry> MakeLanceTableEntryLike(const LanceTableEntry& like,
                                                    CreateTableInfo& info) {
  if (like.IsNamespaceBacked()) {
    return make_uniq<LanceTableEntry>(like.catalog, like.schema, info, like.NamespaceConfig());
  }
  return make_uniq<LanceTableEntry>(like.catalog, like.schema, info, like.DatasetUri());
}

}

LanceTableEntry::LanceTableEntry(Catalog& catalog, SchemaCatalogEntry& schema,
                                 CreateTableInfo& info, LanceNamespaceTableConfig config)
    : TableCatalogEntry(catalog, schema, info),
      dataset_uri(LanceNamespaceDisplayUri(config)),
      namespace_config(make_uniq<LanceNamespaceTableConfig>(std::move(config))),
      columns(std::move(info.columns)) {
  partition_column = PartitionColumnFromKeys(info);
}

void LanceTableEntry::CopyEntryStateTo(LanceTableEntry& target) const {
  target.SetCoercedColumnNames(coerced_column_names);
  target.partition_column = partition_column;
  target.SetPartitionMetadata(partition_store, partition_table_id);
  target.SetRegistryMetadata(registry_store, registry_table_id);
  target.SetDisplayUri(DisplayUri());
  if (IsUnreadableDataset()) {
    target.SetUnreadableDataset(UnreadableDatasetError());
  }
}

unique_ptr<LanceTableEntry> LanceTableEntry::Renamed(const Identifier& new_name) const {
  auto create_info = make_uniq<CreateTableInfo>(schema, new_name);
  create_info->temporary = temporary;
  create_info->internal = internal;
  create_info->comment = comment;
  create_info->tags = tags;
  create_info->columns = columns.Copy();
  for (const auto& constraint : constraints) {
    create_info->constraints.push_back(constraint->Copy());
  }
  auto renamed = MakeLanceTableEntryLike(*this, *create_info);
  CopyEntryStateTo(*renamed);
  return renamed;
}

namespace {

unique_ptr<CatalogEntry> BuildUpdatedLanceTableEntry(ClientContext& context,
                                                     const LanceTableEntry& base, bool internal) {
  string display_uri;
  const LanceDatasetHandle dataset = LanceOpenTableDataset(context, base, display_uri, false);

  CreateTableInfo create_info(base.schema, base.name);
  create_info.internal = internal;
  create_info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;

  vector<string> coerced;
  LancePopulateColumnsFromDataset(context, dataset.Handle(), create_info.columns,
                                  &create_info.constraints, &coerced);

  auto entry = MakeLanceTableEntryLike(base, create_info);
  entry->SetCoercedColumnNames(std::move(coerced));
  entry->SetRegistryMetadata(base.RegistryStore(), base.RegistryTableId());
  entry->SetDisplayUri(base.DisplayUri());
  LanceApplyTableCommentMetadata(dataset.Handle(), *entry);

  return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
}

unique_ptr<CatalogEntry> ReloadLanceTableEntryAfterAlter(ClientContext& context,
                                                         const LanceTableEntry& table) {
  LanceInvalidateDatasetCacheForTable(context, table);
  return BuildUpdatedLanceTableEntry(context, table, table.internal);
}

[[noreturn]] void ThrowLanceAlterFailure(const string& action, const string& display_uri) {
  throw IOException("Failed to " + action + " in Lance dataset: " + display_uri +
                    LanceFormatErrorSuffix());
}

void ValidateAlterColumnTypeTarget(const LogicalType& type) {
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::FLOAT:
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::DATE:
    case LogicalTypeId::TIME:
    case LogicalTypeId::TIMESTAMP:
    case LogicalTypeId::TIMESTAMP_TZ:
    case LogicalTypeId::VARCHAR:
    case LogicalTypeId::BLOB:
    case LogicalTypeId::LIST:
    case LogicalTypeId::ARRAY:
      return;
    default:
      break;
  }
  throw NotImplementedException(
      "Lance ALTER COLUMN TYPE only supports a limited set of DuckDB types "
      "(BOOLEAN, integer/floating, DATE/TIME/TIMESTAMP, VARCHAR, BLOB, "
      "LIST, ARRAY).");
}

bool IsImplicitCastUsingExpression(const ParsedExpression& expr, const Identifier& column_name,
                                   const LogicalType& target_type) {
  if (expr.GetExpressionClass() != ExpressionClass::CAST) {
    return false;
  }
  const auto& cast_expr = expr.Cast<CastExpression>();
  if (cast_expr.IsTryCast()) {
    return false;
  }

  LogicalType expression_cast_type;
  if (!LanceProbeAllows(
          [&] { expression_cast_type = UnboundType::TryDefaultBind(cast_expr.TargetType()); })) {
    return false;
  }
  if (expression_cast_type != target_type) {
    return false;
  }
  if (cast_expr.Child().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
    return false;
  }
  const auto& col_ref = cast_expr.Child().Cast<ColumnRefExpression>();
  if (col_ref.ColumnNames().empty()) {
    return false;
  }
  return col_ref.ColumnNames().back() == column_name;
}

unique_ptr<CatalogEntry> LanceAlterTableAddColumn(ClientContext& context, LanceTableEntry& table,
                                                  LanceDatasetHandle& dataset,
                                                  const string& display_uri,
                                                  const AddColumnInfo& add) {
  if (add.if_column_not_exists && table.ColumnExists(add.new_column.Name())) {
    return nullptr;
  }
  vector<string> const names{add.new_column.Name().GetIdentifierName()};
  vector<LogicalType> const types{add.new_column.Type()};

  OwnedArrowSchema new_schema_root;
  auto props = LanceStorageClientProperties(context.GetClientProperties());
  ArrowConverter::ToArrowSchema(&new_schema_root.arrow_schema, types, names, props);

  vector<string> expressions;
  if (add.new_column.HasDefaultValue()) {
    expressions.push_back(add.new_column.DefaultValue().ToString());
  }
  vector<const char*> expr_ptrs = LanceStringPointerArray(expressions);

  auto rc = lance_dataset_add_columns(dataset.Handle(), &new_schema_root.arrow_schema,
                                      expr_ptrs.empty() ? nullptr : expr_ptrs.data(),
                                      expr_ptrs.size(), 0);
  if (rc != 0) {
    ThrowLanceAlterFailure("add column", display_uri);
  }

  if (add.new_column.HasDefaultValue()) {
    string reopen_uri;
    dataset = LanceOpenTableDataset(context, table, reopen_uri, false);
    if (!dataset) {
      throw IOException(
          "Failed to reopen the Lance dataset to store the default "
          "expression for column " +
          add.new_column.Name() + ": " + display_uri + LanceFormatErrorSuffix());
    }
    auto default_expr = add.new_column.DefaultValue().ToString();
    auto metadata_rc = lance_dataset_update_field_metadata(
        dataset.Handle(), add.new_column.Name().c_str(), kLanceFieldDefaultExprMetadataKey,
        default_expr.c_str());
    if (metadata_rc != 0) {
      throw IOException("Failed to store the default expression for column " +
                        add.new_column.Name() + " in the Lance dataset: " + display_uri +
                        LanceFormatErrorSuffix());
    }
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableRemoveColumn(ClientContext& context, LanceTableEntry& table,
                                                     const LanceDatasetHandle& dataset,
                                                     const string& display_uri,
                                                     const RemoveColumnInfo& drop) {
  if (drop.if_column_exists && !table.ColumnExists(drop.removed_column)) {
    return nullptr;
  }
  std::array<const char*, 1> cols = {drop.removed_column.c_str()};
  auto rc = lance_dataset_drop_columns(dataset.Handle(), cols.data(), cols.size());
  if (rc != 0) {
    ThrowLanceAlterFailure("drop column", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableRenameColumn(ClientContext& context, LanceTableEntry& table,
                                                     const LanceDatasetHandle& dataset,
                                                     const string& display_uri,
                                                     const RenameColumnInfo& rename) {
  auto rc = lance_dataset_alter_columns_rename(dataset.Handle(), rename.old_name.c_str(),
                                               rename.new_name.c_str());
  if (rc != 0) {
    ThrowLanceAlterFailure("rename column", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableChangeColumnType(ClientContext& context,
                                                         LanceTableEntry& table,
                                                         const LanceDatasetHandle& dataset,
                                                         const string& display_uri,
                                                         const ChangeColumnTypeInfo& cast) {
  ValidateAlterColumnTypeTarget(cast.target_type);
  if (!cast.expression ||
      !IsImplicitCastUsingExpression(*cast.expression, cast.GetColumnName(), cast.target_type)) {
    throw NotImplementedException(
        "Lance ALTER COLUMN TYPE only supports implicit USING (i.e., a "
        "simple CAST of the original column)");
  }

  OwnedArrowSchema new_type_schema;
  auto props = LanceStorageClientProperties(context.GetClientProperties());
  ArrowConverter::ToArrowSchema(&new_type_schema.arrow_schema, {cast.target_type},
                                {cast.GetColumnName().GetIdentifierName()}, props);

  auto rc = lance_dataset_alter_columns_cast(dataset.Handle(),
                                             cast.GetColumnName().GetIdentifierName().c_str(),
                                             &new_type_schema.arrow_schema);
  if (rc != 0) {
    ThrowLanceAlterFailure("change column type", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableSetNotNull(ClientContext& context, LanceTableEntry& table,
                                                   const LanceDatasetHandle& dataset,
                                                   const string& display_uri,
                                                   const SetNotNullInfo& nn) {
  auto rc = lance_dataset_alter_columns_set_nullable(
      dataset.Handle(), nn.column_path[0].GetIdentifierName().c_str(), 0);
  if (rc != 0) {
    ThrowLanceAlterFailure("set NOT NULL", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableDropNotNull(ClientContext& context, LanceTableEntry& table,
                                                    const LanceDatasetHandle& dataset,
                                                    const string& display_uri,
                                                    const DropNotNullInfo& nn) {
  auto rc = lance_dataset_alter_columns_set_nullable(
      dataset.Handle(), nn.column_path[0].GetIdentifierName().c_str(), 1);
  if (rc != 0) {
    ThrowLanceAlterFailure("drop NOT NULL", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

}

unique_ptr<CatalogEntry> LanceTableEntry::AlterEntry(CatalogTransaction transaction,
                                                     AlterInfo& info) {
  if (!transaction.context) {
    throw InternalException("LanceTableEntry::AlterEntry missing client context");
  }
  return AlterEntry(*transaction.context, info);
}

namespace {

bool LanceAlterTableNeedsMemWalDetach(const AlterTableInfo& alter) {
  switch (alter.alter_table_type) {
    case AlterTableType::ADD_COLUMN:
    case AlterTableType::REMOVE_COLUMN:
    case AlterTableType::RENAME_COLUMN:
    case AlterTableType::ALTER_COLUMN_TYPE:
    case AlterTableType::SET_NOT_NULL:
    case AlterTableType::DROP_NOT_NULL:
      return true;
    default:
      return false;
  }
}

bool LanceAlterTableSkipsMemWalDetach(LanceTableEntry& table, const AlterTableInfo& alter,
                                      bool mem_wal_enabled, const string& display_uri) {
  if (alter.alter_table_type != AlterTableType::ADD_COLUMN) {
    return false;
  }
  const auto& add = alter.Cast<AddColumnInfo>();
  if (!table.ColumnExists(add.new_column.Name())) {
    return false;
  }
  if (mem_wal_enabled && add.new_column.HasDefaultValue()) {
    throw IOException("Failed to add column to Lance dataset: " + display_uri +
                      " (Lance error: Column " + add.new_column.Name().GetIdentifierName() +
                      " already exists in the dataset)");
  }
  return true;
}

unique_ptr<CatalogEntry> ApplyLanceTableAlter(ClientContext& context, LanceTableEntry& table,
                                              LanceDatasetHandle& dataset,
                                              const AlterTableInfo& alter,
                                              const string& display_uri) {
  switch (alter.alter_table_type) {
    case AlterTableType::ADD_COLUMN:
      return LanceAlterTableAddColumn(context, table, dataset, display_uri,
                                      alter.Cast<AddColumnInfo>());
    case AlterTableType::REMOVE_COLUMN:
      return LanceAlterTableRemoveColumn(context, table, dataset, display_uri,
                                         alter.Cast<RemoveColumnInfo>());
    case AlterTableType::RENAME_COLUMN:
      return LanceAlterTableRenameColumn(context, table, dataset, display_uri,
                                         alter.Cast<RenameColumnInfo>());
    case AlterTableType::ALTER_COLUMN_TYPE:
      return LanceAlterTableChangeColumnType(context, table, dataset, display_uri,
                                             alter.Cast<ChangeColumnTypeInfo>());
    case AlterTableType::SET_NOT_NULL:
      return LanceAlterTableSetNotNull(context, table, dataset, display_uri,
                                       alter.Cast<SetNotNullInfo>());
    case AlterTableType::DROP_NOT_NULL:
      return LanceAlterTableDropNotNull(context, table, dataset, display_uri,
                                        alter.Cast<DropNotNullInfo>());
    default:
      throw NotImplementedException("ALTER TABLE operation not supported for Lance tables");
  }
}

void InitializeMemWalAfterAlter(ClientContext& context, LanceTableEntry& table,
                                LanceDatasetHandle& dataset, const CatalogEntry* result) {
  const auto& constraints =
      result != nullptr ? result->Cast<LanceTableEntry>().GetConstraints() : table.GetConstraints();
  LanceInitializeMemWalForNewTable(dataset.Handle(), LancePrimaryKeyColumns(constraints));
  LanceInvalidateDatasetCacheForTable(context, table);
}

void RestoreMemWalAfterFailedAlter(ClientContext& context, LanceTableEntry& table,
                                   LanceDatasetHandle& dataset, const string& display_uri) {
  try {
    LanceInitializeMemWalForNewTable(dataset.Handle(),
                                     LancePrimaryKeyColumns(table.GetConstraints()));
    LanceInvalidateDatasetCacheForTable(context, table);
  } catch (const std::exception& error) {
    DUCKDB_LOG_WARNING(context, "hyleon: failed to restore MemWAL after ALTER TABLE at %s: %s",
                       display_uri, error.what());
  } catch (...) {
    DUCKDB_LOG_WARNING(context, "hyleon: failed to restore MemWAL after ALTER TABLE at %s",
                       display_uri);
  }
}

}

unique_ptr<CatalogEntry> LanceTableEntry::AlterEntry(ClientContext& context, AlterInfo& info) {
  string display_uri;
  LanceDatasetHandle dataset = LanceOpenTableDataset(context, *this, display_uri);

  if (info.type == AlterType::ALTER_TABLE) {
    auto& alter = info.Cast<AlterTableInfo>();
    if (alter.alter_table_type == AlterTableType::ADD_COLUMN) {
      auto& add = info.Cast<AddColumnInfo>();
      if (add.if_column_not_exists && ColumnExists(add.new_column.Name())) {
        return nullptr;
      }
    }
    if (alter.alter_table_type == AlterTableType::REMOVE_COLUMN) {
      auto& drop = info.Cast<RemoveColumnInfo>();
      if (drop.if_column_exists && !ColumnExists(drop.removed_column)) {
        return nullptr;
      }
    }
    const bool mem_wal_enabled = LanceDatasetMemWalEnabled(dataset.Handle());
    const bool skip_mem_wal_detach =
        LanceAlterTableSkipsMemWalDetach(*this, alter, mem_wal_enabled, display_uri);
    const bool needs_mem_wal_detach = LanceAlterTableNeedsMemWalDetach(alter);
    bool mem_wal_detached = false;
    if (needs_mem_wal_detach && !skip_mem_wal_detach && mem_wal_enabled) {
      LanceInvalidateDatasetCacheForTable(context, *this);
      if (lance_dataset_mem_wal_detach(dataset.Handle()) != 0) {
        throw IOException("Failed to detach MemWAL from Lance table: " + display_uri +
                          LanceFormatErrorSuffix());
      }
      mem_wal_detached = true;
    }
    try {
      auto result = ApplyLanceTableAlter(context, *this, dataset, alter, display_uri);
      if (mem_wal_detached) {
        InitializeMemWalAfterAlter(context, *this, dataset, result.get());
      }
      return result;
    } catch (...) {
      if (mem_wal_detached) {
        RestoreMemWalAfterFailedAlter(context, *this, dataset, display_uri);
      }
      throw;
    }
  }

  switch (info.type) {
    case AlterType::SET_COMMENT: {
      auto& comment = info.Cast<SetCommentInfo>();
      LanceUpdateTableComment(dataset.Handle(), display_uri, comment.comment_value);
      return ReloadLanceTableEntryAfterAlter(context, *this);
    }
    case AlterType::SET_COLUMN_COMMENT: {
      auto& comment = info.Cast<SetColumnCommentInfo>();
      LanceUpdateColumnComment(dataset.Handle(), display_uri,
                               comment.column_name.GetIdentifierName(), comment.comment_value);
      return ReloadLanceTableEntryAfterAlter(context, *this);
    }
    default:
      throw NotImplementedException("ALTER is not supported for Lance tables");
  }
}

unique_ptr<CatalogEntry> LanceTableEntry::Copy(ClientContext& context) const {
  (void)context;
  auto create_info = make_uniq<CreateTableInfo>(schema, name);
  create_info->temporary = temporary;
  create_info->internal = internal;
  create_info->comment = comment;
  create_info->tags = tags;
  create_info->columns = columns.Copy();
  for (const auto& c : constraints) {
    create_info->constraints.push_back(c->Copy());
  }
  auto copy = MakeLanceTableEntryLike(*this, *create_info);
  CopyEntryStateTo(*copy);
  return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(copy));
}

TableFunction LanceTableEntry::GetScanFunction(ClientContext& context,
                                               unique_ptr<FunctionData>& bind_data) {
  auto result = make_uniq<LanceScanBindData>();
  result->table_entry = this;
  result->partition_column = partition_column;
  if (!partition_column.empty() && partition_store != nullptr && partition_table_id > 0) {
    auto partitions = partition_store->ListPartitions(partition_table_id);
    auto leaves = PartitionLeavesFromMetadata(partitions);
    auto plan = SelectLancePartitionLeaves(leaves, std::nullopt, std::nullopt);
    string registry_location;
    LanceRegistryCatalog registry;
    if (TryReadLanceRegistryCatalog(context, catalog.GetName().GetIdentifierName(), registry)) {
      registry_location = registry.location;
    }
    result->partition_leaf_paths.reserve(plan.selected.size());
    result->partition_leaves.reserve(plan.selected.size());
    for (const auto& leaf : plan.selected) {
      const auto path = LanceResolveRegistryLocation(registry_location, leaf.location);
      result->partition_leaf_paths.push_back(path);
      LanceScanBindData::PartitionLeaf runtime_leaf;
      runtime_leaf.range = leaf.range;
      runtime_leaf.path = path;
      runtime_leaf.entry = LanceGetOrOpenDatasetEntry(context, path);
      runtime_leaf.dataset = runtime_leaf.entry ? runtime_leaf.entry->Handle() : nullptr;
      if (runtime_leaf.dataset == nullptr) {
        throw IOException("partition leaf dataset is not readable: " + path);
      }
      result->partition_leaves.push_back(std::move(runtime_leaf));
    }
    result->partition_full_scan = plan.full_scan;
    result->partition_selected_count = plan.selected.size();
    result->partition_pruned_count = plan.pruned_count(leaves.size());
  }
  result->file_path = dataset_uri;
  if (!result->partition_leaves.empty()) {
    result->dataset_entry = result->partition_leaves.front().entry;
    result->dataset = result->partition_leaves.front().dataset;
    result->file_path = result->partition_leaves.front().path;
  } else {
    string display_uri;
    if (const auto& cached = CachedDatasetEntry();
        cached && LanceCanUseCachedDatasetHandle(context, *this)) {
      result->dataset_entry = cached;
      display_uri = cached->DisplayUri();
      result->dataset_cache_hit = true;
    } else {
      result->dataset_entry = LanceGetOrOpenDatasetEntryForTable(context, *this, display_uri,
                                                                 &result->dataset_cache_hit);
    }
    result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
    result->file_path = display_uri;
    LanceRequireDataset(result->dataset, result->file_path);
  }

  result->mem_wal_enabled = LanceDatasetMemWalEnabled(result->dataset);
  LanceLoadScanSchema(context, *result);

  auto function = LanceTableScanFunction();
  if (result->mem_wal_enabled) {
    function.sampling_pushdown = false;
  }
  bind_data = std::move(result);
  return function;
}

}  // namespace duckdb::hyleon::storage::lance::catalog
