#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"

#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/index_ddl.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <cstdint>
#include <utility>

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
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::index {

namespace {
LanceTableEntry* LookupIndexTableEntry(ClientContext& context, const string& catalog,
                                       const string& schema, const string& table) {
  auto& entry =
      Catalog::GetEntry(context, CatalogType::TABLE_ENTRY,
                        QualifiedName(Identifier(catalog), Identifier(schema), Identifier(table)));
  return TryAsLanceTableEntry(entry);
}

LanceTableEntry& ResolveIndexTableTarget(ClientContext& context, const string& catalog,
                                         const string& schema, const string& table,
                                         const char* function_name) {
  auto* lance_entry = LookupIndexTableEntry(context, catalog, schema, table);
  if (lance_entry == nullptr) {
    throw NotImplementedException(string(function_name) + " only supports tables backed by Lance");
  }
  return *lance_entry;
}

LanceTableEntry& ResolveIndexTableTargetForExecution(ClientContext& context, const string& catalog,
                                                     const string& schema, const string& table,
                                                     const char* function_name) {
  auto* lance_entry = LookupIndexTableEntry(context, catalog, schema, table);
  if (lance_entry == nullptr) {
    throw InternalException(string(function_name) + " resolved non-Lance table entry");
  }
  return *lance_entry;
}
}

struct LanceIndexDdlBindData final : public FunctionData {
  string catalog;
  string schema;
  string table;
  string index_name;
  bool if_exists = false;
  bool no_op = false;
  bool registry_backed = false;
  int64_t table_id = 0;
  int64_t index_id = 0;
  int64_t index_version = 0;
  string table_text;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    auto copy = make_uniq<LanceIndexDdlBindData>();
    copy->catalog = catalog;
    copy->schema = schema;
    copy->table = table;
    copy->index_name = index_name;
    copy->if_exists = if_exists;
    copy->no_op = no_op;
    copy->registry_backed = registry_backed;
    copy->table_id = table_id;
    copy->index_id = index_id;
    copy->index_version = index_version;
    copy->table_text = table_text;
    return copy;
  }

  [[nodiscard]] bool Equals(const FunctionData& other_p) const override {
    const auto& other = other_p.Cast<LanceIndexDdlBindData>();
    return catalog == other.catalog && schema == other.schema && table == other.table &&
           index_name == other.index_name && if_exists == other.if_exists && no_op == other.no_op &&
           registry_backed == other.registry_backed && table_id == other.table_id &&
           index_id == other.index_id && index_version == other.index_version &&
           table_text == other.table_text;
  }
};

namespace {

LanceDatasetHandle OpenIndexDdlDataset(ClientContext& context,
                                       const LanceIndexDdlBindData& bind_data,
                                       const char* function_name) {
  string display_uri;
  auto& lance_entry = ResolveIndexTableTargetForExecution(
      context, bind_data.catalog, bind_data.schema, bind_data.table, function_name);
  return LanceOpenTableDataset(context, lance_entry, display_uri);
}

void InvalidateIndexDdlDatasetCache(ClientContext& context, const LanceIndexDdlBindData& bind_data,
                                    const char* function_name) {
  auto& lance_entry = ResolveIndexTableTargetForExecution(
      context, bind_data.catalog, bind_data.schema, bind_data.table, function_name);
  LanceInvalidateDatasetCacheForTable(context, lance_entry);
}

}

struct LanceIndexDdlGlobalState final : public GlobalTableFunctionState {
  bool finished = false;
};

namespace {

unique_ptr<FunctionData> LanceDropIndexNamedBind(ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  if (input.inputs.size() != 2) {
    throw BinderException("DROP INDEX requires an index name");
  }
  for (const auto& i : input.inputs) {
    if (i.IsNull()) {
      throw BinderException("DROP INDEX inputs cannot be NULL");
    }
  }
  auto index_name = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  auto if_exists = duckdb::hyleon::extension::ArgumentCastBool(input, 1, "bind");
  if (index_name.empty()) {
    throw BinderException("DROP INDEX index name cannot be empty");
  }

  string catalog;
  string schema;
  string table;
  bool no_op = false;
  int64_t table_id = 0;
  int64_t index_id = 0;
  int64_t index_version = 0;
  string table_text;
  if (!MetadataStoreConfigured(context)) {
    if (if_exists) {
      no_op = true;
    } else {
      ThrowLanceIndexMissing(index_name);
    }
  } else {
    auto& store = GetMetadataStore(context);
    const auto snapshot_tsn = LanceEnsureRegistrySnapshot(context, store);
    ::hyleon::metadata::IndexInfo existing;
    ::hyleon::metadata::ResolvedTableEntry resolved;
    const bool found =
        (snapshot_tsn > 0 ? store.GetIndexAtSnapshot(index_name, snapshot_tsn, existing)
                          : store.GetIndex(index_name, existing)) &&
        ::hyleon::metadata::ResolveTableById(store, existing.table_id, resolved);
    if (!found) {
      if (if_exists) {
        no_op = true;
      } else {
        ThrowLanceIndexMissing(index_name);
      }
    } else {
      auto& lance_entry = ResolveIndexTableTarget(
          context, resolved.catalog.name, resolved.schema.name, resolved.table.name, "DROP INDEX");
      lance_entry.CheckCatalogWritable("DROP INDEX");
      RequireLanceTableOwner(context, lance_entry.RegistryTableId(), resolved.catalog.name,
                             resolved.schema.name, resolved.table.name, "DROP INDEX");
      catalog = resolved.catalog.name;
      schema = resolved.schema.name;
      table = resolved.table.name;
      table_id = resolved.table.id;
      index_id = existing.id;
      index_version = existing.version;
      table_text = catalog + "." + schema + "." + table;
    }
  }

  return_types = {LogicalType::BIGINT};
  names = {"Count"};
  auto result = make_uniq<LanceIndexDdlBindData>();
  result->catalog = std::move(catalog);
  result->schema = std::move(schema);
  result->table = std::move(table);
  result->index_name = std::move(index_name);
  result->if_exists = if_exists;
  result->no_op = no_op;
  result->registry_backed = !no_op;
  result->table_id = table_id;
  result->index_id = index_id;
  result->index_version = index_version;
  result->table_text = std::move(table_text);
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceIndexDdlInitGlobal(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<LanceIndexDdlGlobalState>();
}

void LanceDropIndexFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  auto& gstate = data.global_state->Cast<LanceIndexDdlGlobalState>();
  if (gstate.finished) {
    output.SetChildCardinality(0);
    return;
  }
  gstate.finished = true;

  const auto& bind_data = data.bind_data->Cast<LanceIndexDdlBindData>();
  if (bind_data.no_op) {
    output.SetChildCardinality(0);
    return;
  }
  auto& store = GetMetadataStore(context);
  auto& lance_entry = ResolveIndexTableTargetForExecution(
      context, bind_data.catalog, bind_data.schema, bind_data.table, "__lance_drop_index_table");
  lance_entry.CheckCatalogWritable("DROP INDEX");
  RequireLanceTableOwner(context, lance_entry.RegistryTableId(), bind_data.catalog,
                         bind_data.schema, bind_data.table, "DROP INDEX");
  const string dataset_path = lance_entry.DatasetUri();
  auto& table_catalog = lance_entry.catalog;
  auto alter = LanceBeginTrackedTableAlter(context, lance_entry);
  auto dataset = OpenIndexDdlDataset(context, bind_data, "__lance_drop_index_table");

  auto rc = lance_dataset_drop_index(dataset.Handle(), bind_data.index_name.c_str());
  dataset = LanceDatasetHandle();
  if (rc != 0) {
    throw IOException("Failed to drop Lance index" + LanceFormatErrorSuffix());
  }
  InvalidateIndexDdlDatasetCache(context, bind_data, "__lance_drop_index_table");
  alter.Finish(context, dataset_path);

  if (bind_data.registry_backed) {
    LanceRecordDdlDropIndex(context, table_catalog, store, bind_data.table_id, bind_data.index_id,
                            bind_data.index_version);
    LanceMarkIndexMetadataChanged(context, table_catalog);
  }

  output.SetChildCardinality(0);
}
}

TableFunction LanceDropIndexNamedTableFunction() {
  TableFunction function("__hyleon_drop_index", {LogicalType::VARCHAR, LogicalType::BOOLEAN},
                         LanceDropIndexFunc, LanceDropIndexNamedBind, LanceIndexDdlInitGlobal);
  return function;
}

}
