#include <array>
#include "duckdb.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/bind_context.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/where_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include "../auth/access_control.hpp"
#include "exception_runner.hpp"
#include "json_reader.hpp"
#include "json_support.hpp"
#include "lance_catalog_registry.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_dataset_name.hpp"
#include "lance_ffi.hpp"
#include "lance_index_incremental.hpp"
#include "lance_maintenance_op.hpp"
#include "lance_metadata_store.hpp"
#include "lance_resolver.hpp"
#include "lance_statement_grammar.hpp"
#include "lance_table_entry.hpp"
#include "metadata/metadata_store.hpp"
#include "parser_extension_plan.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/fragment_cache_metrics.hpp"
#include "positional_arguments.hpp"
#include "string_util.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace duckdb {

namespace {

LanceDatasetHandle TryOpenDatasetForMaintenanceInput(ClientContext& context,
                                                     const string& input_str,
                                                     string& out_display_uri, bool at_snapshot) {
  auto* lance_entry = TryResolveLanceTableEntry(context, input_str);
  if (lance_entry == nullptr) {
    return {};
  }
  return LanceOpenTableDataset(context, *lance_entry, out_display_uri, at_snapshot);
}

}  // namespace

struct LanceMaintenanceBindData final : public FunctionData {
  LanceMaintenanceBindData(string dataset_uri_p, string input_str_p, LanceMaintenanceOp op_p,
                           string options_json_p, string index_name_p, bool all_tables_p,
                           bool index_by_name_p, unique_ptr<Expression> fragment_filter_p = nullptr,
                           string fragment_filter_sql_p = string())
      : dataset_uri(std::move(dataset_uri_p)),
        input_str(std::move(input_str_p)),
        op(op_p),
        options_json(std::move(options_json_p)),
        index_name(std::move(index_name_p)),
        all_tables(all_tables_p),
        index_by_name(index_by_name_p),
        fragment_filter(std::move(fragment_filter_p)),
        fragment_filter_sql(std::move(fragment_filter_sql_p)) {}

  string dataset_uri;
  string input_str;
  LanceMaintenanceOp op;
  string options_json;
  string index_name;
  bool all_tables = false;
  bool index_by_name = false;
  unique_ptr<Expression> fragment_filter;
  string fragment_filter_sql;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    return make_uniq<LanceMaintenanceBindData>(
        dataset_uri, input_str, op, options_json, index_name, all_tables, index_by_name,
        fragment_filter ? fragment_filter->Copy() : nullptr, fragment_filter_sql);
  }

  [[nodiscard]] bool Equals(const FunctionData& other_p) const override {
    const auto& other = other_p.Cast<LanceMaintenanceBindData>();
    return dataset_uri == other.dataset_uri && input_str == other.input_str && op == other.op &&
           options_json == other.options_json && index_name == other.index_name &&
           all_tables == other.all_tables && index_by_name == other.index_by_name &&
           fragment_filter_sql == other.fragment_filter_sql;
  }
};

struct LanceMaintenanceTarget {
  string catalog;
  string schema;
  string table;
};

struct LanceMaintenanceGlobalState final : public GlobalTableFunctionState {
  bool finished = false;
  bool enumerated = false;
  idx_t next_target = 0;
  vector<LanceMaintenanceTarget> targets;
};

namespace {

namespace yy = duckdb_yyjson;

vector<hyleon::pgwire::FragmentDisplay> GatherMaintenanceFragments(
    ClientContext& context, const LanceMaintenanceBindData& bind_data, void* dataset) {
  vector<hyleon::pgwire::FragmentDisplay> fragments;
  auto source = hyleon::pgwire::GetCatalogDisplaySource();
  if (source && !bind_data.input_str.empty() &&
      TryResolveLanceTableEntry(context, bind_data.input_str) != nullptr) {
    const auto default_database = LanceDefaultCatalogName(context);
    for (const auto& fragment :
         source->ListFragments(context, bind_data.input_str, default_database)) {
      fragments.push_back({fragment.fragment_id, fragment.num_rows, fragment.disk_bytes});
    }
    return fragments;
  }
  size_t count = 0;
  auto* stats = lance_dataset_list_fragment_stats(dataset, &count);
  if (stats == nullptr) {
    throw IOException("Failed to list Lance fragments" + LanceFormatErrorSuffix());
  }
  const std::span<const LanceFragmentStats> view(stats, count);
  for (const auto& fragment : view) {
    const int64_t disk_bytes =
        fragment.disk_bytes_complete != 0 ? static_cast<int64_t>(fragment.disk_bytes) : -1;
    fragments.push_back(
        {static_cast<int64_t>(fragment.fragment_id), fragment.num_rows, disk_bytes});
  }
  lance_free_fragment_stats_list(stats, count);
  return fragments;
}

string FragmentBindingAlias(const string& input_str) {
  string name = physical_ai::PathBasename(input_str);
  if (IsLanceDatasetDirectoryName(name)) {
    name = LanceDatasetNameFromDirectoryName(name);
  }
  const auto dot = name.find_last_of('.');
  if (dot != string::npos) {
    name = name.substr(dot + 1);
  }
  return name.empty() ? string("fragments") : name;
}

vector<int64_t> EvaluateFragmentFilter(ClientContext& context, const Expression& expression,
                                       const vector<hyleon::pgwire::FragmentDisplay>& fragments) {
  vector<int64_t> selected;
  if (fragments.empty()) {
    return selected;
  }
  const vector<LogicalType> types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), types);
  ExpressionExecutor executor(context, expression);
  SelectionVector selection(STANDARD_VECTOR_SIZE);
  for (idx_t offset = 0; offset < fragments.size(); offset += STANDARD_VECTOR_SIZE) {
    const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, fragments.size() - offset);
    auto& id_vector = chunk.data[0];
    auto& row_vector = chunk.data[1];
    auto& bytes_vector = chunk.data[2];
    id_vector.SetVectorType(VectorType::FLAT_VECTOR);
    row_vector.SetVectorType(VectorType::FLAT_VECTOR);
    bytes_vector.SetVectorType(VectorType::FLAT_VECTOR);
    const std::span<int64_t> ids(FlatVector::GetDataMutable<int64_t>(id_vector), count);
    const std::span<int64_t> rows(FlatVector::GetDataMutable<int64_t>(row_vector), count);
    const std::span<int64_t> bytes(FlatVector::GetDataMutable<int64_t>(bytes_vector), count);
    auto& id_validity = FlatVector::ValidityMutable(id_vector);
    auto& row_validity = FlatVector::ValidityMutable(row_vector);
    auto& bytes_validity = FlatVector::ValidityMutable(bytes_vector);
    for (idx_t i = 0; i < count; i++) {
      const auto& fragment = fragments[offset + i];
      ids[i] = fragment.fragment_id;
      id_validity.SetValid(i);
      rows[i] = fragment.num_rows;
      if (fragment.num_rows < 0) {
        row_validity.SetInvalid(i);
      } else {
        row_validity.SetValid(i);
      }
      bytes[i] = fragment.disk_bytes;
      if (fragment.disk_bytes < 0) {
        bytes_validity.SetInvalid(i);
      } else {
        bytes_validity.SetValid(i);
      }
    }
    chunk.SetChildCardinality(count);
    const idx_t selected_count = executor.SelectExpression(chunk, selection);
    selected.reserve(selected.size() + selected_count);
    for (idx_t i = 0; i < selected_count; i++) {
      selected.push_back(ids[selection.get_index(i)]);
    }
  }
  return selected;
}

bool FindFragmentFilterSql(const string& options_json, string& out_sql) {
  if (options_json.empty()) {
    return false;
  }
  yy::yyjson_read_err error{};
  const auto document = physical_ai::JSONDocument::Parse(options_json, 0, error);
  if (!document) {
    return false;
  }
  auto* filter = physical_ai::JSONField(document.Root(), "fragment_filter");
  if (filter == nullptr) {
    return false;
  }
  auto filter_sql = physical_ai::TryReadJSONString(filter);
  if (!filter_sql) {
    throw BinderException("fragment_filter must be an expression string");
  }
  out_sql = std::move(*filter_sql);
  return true;
}

unique_ptr<Expression> BindFragmentFilter(ClientContext& context, const string& filter_sql,
                                          const string& input_str) {
  Parser parser(context);
  auto parsed = parser.ParseSingleExpression(filter_sql);
  auto binder = Binder::CreateBinder(context);
  const vector<Identifier> names = {Identifier("fragment_id"), Identifier("num_rows"),
                                    Identifier("disk_bytes")};
  const vector<LogicalType> types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
  binder->bind_context.AddGenericBinding(TableIndex(0), Identifier(FragmentBindingAlias(input_str)),
                                         names, types);
  WhereBinder filter_binder(*binder, context);
  auto expression = filter_binder.Bind(parsed);
  if (expression->GetReturnType().id() != LogicalTypeId::BOOLEAN) {
    throw BinderException("FRAGMENTS WHERE expression must return BOOLEAN");
  }
  bool has_subquery = false;
  ExpressionIterator::VisitExpressionClass(*expression, ExpressionClass::BOUND_SUBQUERY,
                                           [&](const Expression&) { has_subquery = true; });
  if (has_subquery) {
    throw NotImplementedException("FRAGMENTS WHERE does not support subqueries");
  }
  vector<ColumnBinding> bindings = {ColumnBinding(TableIndex(0), ProjectionIndex(0)),
                                    ColumnBinding(TableIndex(0), ProjectionIndex(1)),
                                    ColumnBinding(TableIndex(0), ProjectionIndex(2))};
  ColumnBindingResolver resolver(std::move(bindings), types);
  resolver.VisitExpression(&expression);
  return expression;
}

string ResolveLanceMaintenanceOptionsJson(ClientContext& context,
                                          const LanceMaintenanceBindData& bind_data,
                                          void* dataset) {
  if (bind_data.op != LanceMaintenanceOp::OPTIMIZE || bind_data.options_json.empty() ||
      !bind_data.fragment_filter) {
    return bind_data.options_json;
  }
  yy::yyjson_read_err error{};
  const auto options = physical_ai::JSONDocument::Parse(bind_data.options_json, 0, error);
  if (!options) {
    return bind_data.options_json;
  }
  auto fragments = GatherMaintenanceFragments(context, bind_data, dataset);
  const auto selected = EvaluateFragmentFilter(context, *bind_data.fragment_filter, fragments);
  auto* mutable_doc = yy::yyjson_doc_mut_copy(options.Get(), nullptr);
  if (mutable_doc == nullptr) {
    throw InternalException("could not copy maintenance options");
  }
  auto* mutable_root = yy::yyjson_mut_doc_get_root(mutable_doc);
  yy::yyjson_mut_obj_remove_str(mutable_root, "fragment_filter");
  auto* ids = yy::yyjson_mut_arr(mutable_doc);
  for (const auto fragment_id : selected) {
    yy::yyjson_mut_arr_add_sint(mutable_doc, ids, fragment_id);
  }
  yy::yyjson_mut_obj_put(mutable_root, yy::yyjson_mut_strcpy(mutable_doc, "fragments"), ids);
  const physical_ai::JSONWriteArena arena;
  optional<string> result = arena.Write(mutable_doc, 0);
  yy::yyjson_mut_doc_free(mutable_doc);
  if (!result.has_value()) {
    throw InternalException("could not serialize maintenance options");
  }
  return std::move(*result);
}

void RecordSelectedFragments(const LanceMaintenanceBindData& bind_data, const string& options) {
  if (bind_data.op != LanceMaintenanceOp::OPTIMIZE || options.empty()) {
    return;
  }
  yy::yyjson_read_err error{};
  const auto document = physical_ai::JSONDocument::Parse(options, 0, error);
  if (!document) {
    return;
  }
  auto* fragments = physical_ai::JSONField(document.Root(), "fragments");
  if (physical_ai::JSONIsArray(fragments)) {
    hyleon::pgwire::RecordOptimizeFragmentsSelected(yy::yyjson_arr_size(fragments));
  }
}

bool MaintenanceMemWalCompactionEnabled(const LanceMaintenanceBindData& bind_data) {
  if (bind_data.options_json.empty()) {
    return true;
  }
  yy::yyjson_read_err error{};
  const auto document = physical_ai::JSONDocument::Parse(bind_data.options_json, 0, error);
  if (!document) {
    return true;
  }
  auto* field = physical_ai::JSONField(document.Root(), "mem_wal_compaction");
  if (field == nullptr || !yy::yyjson_is_bool(field)) {
    return true;
  }
  return yy::yyjson_get_bool(field);
}

bool MaintenanceMemWalCompactionExhaustive(const LanceMaintenanceBindData& bind_data) {
  if (!MaintenanceMemWalCompactionEnabled(bind_data)) {
    return false;
  }
  if (bind_data.options_json.empty()) {
    return true;
  }
  yy::yyjson_read_err error{};
  const auto document = physical_ai::JSONDocument::Parse(bind_data.options_json, 0, error);
  if (!document) {
    return true;
  }
  const std::array<const char*, 3> keys = {"max_mem_wal_generations", "max_mem_wal_rows",
                                           "max_mem_wal_bytes"};
  return std::ranges::all_of(keys, [&](const char* key) {
    const auto limit = physical_ai::TryReadJSONInt64(physical_ai::JSONField(document.Root(), key));
    return !limit.has_value() || *limit <= 0;
  });
}

string RequireFullMemWalVisibilityOptions(string options_json) {
  const string flag = "\"require_full_mem_wal_visibility\":true";
  if (options_json.empty()) {
    return "{" + flag + "}";
  }
  if (options_json.front() == '{' && options_json.back() == '}') {
    return options_json.size() == 2 ? "{" + flag + "}" : "{" + flag + "," + options_json.substr(1);
  }
  return options_json;
}

string RunLanceMaintenanceOnDataset(ClientContext& context,
                                    const LanceMaintenanceBindData& bind_data, void* dataset,
                                    const string& display_uri) {
  if (bind_data.op == LanceMaintenanceOp::OPTIMIZE) {
  }
  string options_json = ResolveLanceMaintenanceOptionsJson(context, bind_data, dataset);
  if (bind_data.op == LanceMaintenanceOp::OPTIMIZE &&
      MaintenanceMemWalCompactionExhaustive(bind_data)) {
    options_json = RequireFullMemWalVisibilityOptions(std::move(options_json));
  }
  RecordSelectedFragments(bind_data, options_json);
  const char* const options_ptr = options_json.empty() ? nullptr : options_json.c_str();
  int32_t rc = -1;
  char* metrics_ptr = nullptr;
  LanceMaintenanceOpSpecFor(bind_data.op);
  switch (bind_data.op) {
    case LanceMaintenanceOp::OPTIMIZE:
      rc = lance_dataset_optimize_with_options(dataset, options_ptr, &metrics_ptr);
      break;
    case LanceMaintenanceOp::VACUUM:
      rc = lance_dataset_vacuum_with_options(dataset, options_ptr, &metrics_ptr);
      break;
  }
  if (rc != 0) {
    throw IOException("Failed to execute Lance maintenance operation '" +
                      string(LanceMaintenanceMetricName(bind_data.op)) +
                      "' on dataset: " + display_uri + LanceFormatErrorSuffix());
  }
  string metrics_json = "{}";
  if (metrics_ptr != nullptr) {
    metrics_json = LanceTakeFfiString(metrics_ptr);
  }
  return metrics_json;
}

LanceTableEntry& RequireLanceMaintenanceTable(ClientContext& context,
                                              const LanceMaintenanceTarget& target) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(target.catalog));
  auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(target.schema),
                                Identifier(target.table), OnEntryNotFound::THROW_EXCEPTION);
  auto* lance_table = TryAsLanceTableEntry(*entry);
  if (lance_table == nullptr) {
    throw InternalException("maintenance target \"%s.%s.%s\" is not a Lance table", target.catalog,
                            target.schema, target.table);
  }
  return *lance_table;
}

void AppendLanceMaintenanceTargets(ClientContext& context,
                                   vector<LanceMaintenanceTarget>& targets) {
  const string catalog_name = LanceDefaultCatalogName(context);
  LanceRegistryCatalog catalog;
  if (!TryReadLanceRegistryCatalog(context, catalog_name, catalog)) {
    return;
  }
  const auto tree = LanceRegistrySnapshot(*catalog.store);
  auto schemas = LanceRegistryListSchemas(tree, catalog.catalog_id);
  std::sort(schemas.begin(), schemas.end(),
            [](const hyleon::metadata::SchemaInfo& left,
               const hyleon::metadata::SchemaInfo& right) { return left.name < right.name; });
  for (const auto& schema : schemas) {
    auto tables = LanceRegistryListTables(tree, schema.id);
    std::sort(tables.begin(), tables.end(),
              [](const hyleon::metadata::TableInfo& left,
                 const hyleon::metadata::TableInfo& right) { return left.name < right.name; });
    for (const auto& table : tables) {
      targets.push_back({catalog_name, schema.name, table.name});
    }
  }
}

unique_ptr<GlobalTableFunctionState> LanceMaintenanceInitGlobal(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<LanceMaintenanceGlobalState>();
}

unique_ptr<FunctionData> LanceMaintenanceBind(ClientContext& context, TableFunctionBindInput& input,
                                              vector<LogicalType>& return_types,
                                              vector<Identifier>& names, LanceMaintenanceOp op,
                                              idx_t expected_inputs) {
  if (input.inputs.size() != expected_inputs) {
    throw BinderException("invalid argument count");
  }
  LanceMaintenanceOpSpecFor(op);

  const bool all_tables = physical_ai::Argument(input, 0, "bind").IsNull();

  string dataset_uri;
  string input_str;
  if (!all_tables) {
    dataset_uri = ResolveLanceDatasetUri(context, physical_ai::Argument(input, 0, "bind"),
                                         "__lance_maintenance");
    input_str = physical_ai::ArgumentString(input, 0, "bind");
    CheckLanceTableWritable(context, input_str, LanceMaintenanceStatementName(op));
    CheckLanceDatasetPathWritable(context, dataset_uri, LanceMaintenanceStatementName(op));
  }

  string options_json;
  string index_name;
  if (!physical_ai::Argument(input, 1, "bind").IsNull()) {
    options_json = physical_ai::ArgumentString(input, 1, "bind");
  }

  return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
  names = {"Operation", "Target", "MetricsJSON"};
  string fragment_filter_sql;
  unique_ptr<Expression> fragment_filter;
  if (op == LanceMaintenanceOp::OPTIMIZE &&
      FindFragmentFilterSql(options_json, fragment_filter_sql)) {
    if (input_str.empty()) {
      throw BinderException("FRAGMENTS WHERE requires a target");
    }
    fragment_filter = BindFragmentFilter(context, fragment_filter_sql, input_str);
  }
  return make_uniq<LanceMaintenanceBindData>(std::move(dataset_uri), std::move(input_str), op,
                                             std::move(options_json), std::move(index_name),
                                             all_tables, false, std::move(fragment_filter),
                                             std::move(fragment_filter_sql));
}

unique_ptr<FunctionData> LanceCompactBind(ClientContext& context, TableFunctionBindInput& input,
                                          vector<LogicalType>& return_types,
                                          vector<Identifier>& names) {
  return LanceMaintenanceBind(context, input, return_types, names, LanceMaintenanceOp::OPTIMIZE, 2);
}

unique_ptr<FunctionData> LanceCleanupBind(ClientContext& context, TableFunctionBindInput& input,
                                          vector<LogicalType>& return_types,
                                          vector<Identifier>& names) {
  return LanceMaintenanceBind(context, input, return_types, names, LanceMaintenanceOp::VACUUM, 2);
}

void LanceMaintenanceFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output);

TableFunction LanceInternalCompactTableFunction() {
  return TableFunction("__lance_compact_files", {LogicalType::VARCHAR, LogicalType::VARCHAR},
                       LanceMaintenanceFunc, LanceCompactBind, LanceMaintenanceInitGlobal);
}

TableFunction LanceInternalCleanupTableFunction() {
  return TableFunction("__lance_cleanup_old_versions", {LogicalType::VARCHAR, LogicalType::VARCHAR},
                       LanceMaintenanceFunc, LanceCleanupBind, LanceMaintenanceInitGlobal);
}

void LanceMaintenanceFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  auto& gstate = data.global_state->Cast<LanceMaintenanceGlobalState>();
  if (gstate.finished) {
    output.SetChildCardinality(0);
    return;
  }
  CheckLanceStatementIsAutoCommit(context);
  gstate.finished = true;

  const auto& bind_data = data.bind_data->Cast<LanceMaintenanceBindData>();
  const string op_name = LanceMaintenanceMetricName(bind_data.op);
  const char* const statement = LanceMaintenanceStatementName(bind_data.op);
  if (bind_data.all_tables) {
    if (!gstate.enumerated) {
      AppendLanceMaintenanceTargets(context, gstate.targets);
      for (const auto& target : gstate.targets) {
        auto& table = RequireLanceMaintenanceTable(context, target);
        table.CheckCatalogWritable(statement);
        RequireLanceTableOwner(context, table.RegistryTableId(), target.catalog, target.schema,
                               target.table, statement);
      }
      gstate.enumerated = true;
    }
    idx_t count = 0;
    while (gstate.next_target < gstate.targets.size() && count < STANDARD_VECTOR_SIZE) {
      const auto& target = gstate.targets[gstate.next_target++];
      auto& table = RequireLanceMaintenanceTable(context, target);
      table.CheckCatalogWritable(statement);
      RequireLanceTableOwner(context, table.RegistryTableId(), target.catalog, target.schema,
                             target.table, statement);
      auto alter = LanceBeginTrackedTableAlter(context, table);
      string display_uri;
      string metrics_json;
      try {
        if (bind_data.op == LanceMaintenanceOp::OPTIMIZE) {
          LanceInvalidateDatasetCacheForTable(context, table);
        }
        LanceDatasetHandle const dataset = LanceOpenTableDataset(
            context, table, display_uri, bind_data.op != LanceMaintenanceOp::OPTIMIZE);
        metrics_json =
            RunLanceMaintenanceOnDataset(context, bind_data, dataset.Handle(), display_uri);
        LanceSyncTableIndexMetadata(context, table, display_uri, dataset.Handle());
        const int64_t new_version = alter.Finish(context, table.DatasetUri());
        if (alter.tracked && bind_data.op == LanceMaintenanceOp::OPTIMIZE &&
            new_version > alter.old_version && MaintenanceMemWalCompactionExhaustive(bind_data)) {
          LanceMarkTableMaintenanceCompaction(context, table.catalog, *table.RegistryStore(),
                                              alter.table_id);
        }
      } catch (...) {
        alter.Settle(context, table.DatasetUri());
        throw;
      }
      output.data[0].SetValue(count, Value(op_name));
      output.data[1].SetValue(count, Value(display_uri));
      output.data[2].SetValue(count, Value(metrics_json));
      count++;
    }
    if (gstate.next_target >= gstate.targets.size()) {
      gstate.finished = true;
    }
    output.SetChildCardinality(count);
    return;
  }

  gstate.finished = true;

  LanceTableEntry* const table_entry = TryResolveLanceTableEntry(context, bind_data.input_str);
  if (table_entry != nullptr) {
    table_entry->CheckCatalogWritable(statement);
    RequireLanceTableOwner(context, table_entry->RegistryTableId(),
                           table_entry->catalog.GetName().GetIdentifierName(),
                           table_entry->ParentSchema().name.GetIdentifierName(),
                           table_entry->name.GetIdentifierName(), statement);
  } else {
    CheckLanceDatasetPathWritable(context, bind_data.dataset_uri, statement);
    hyleon::auth::RequireSuperuser(context, statement);
  }
  auto alter = table_entry != nullptr ? LanceBeginTrackedTableAlter(context, *table_entry)
                                      : LanceTrackedTableAlter();
  string display_uri = bind_data.dataset_uri;
  string metrics_json;
  try {
    if (bind_data.op == LanceMaintenanceOp::OPTIMIZE && table_entry != nullptr) {
      LanceInvalidateDatasetCacheForTable(context, *table_entry);
    }
    LanceDatasetHandle dataset = TryOpenDatasetForMaintenanceInput(
        context, bind_data.input_str, display_uri, bind_data.op != LanceMaintenanceOp::OPTIMIZE);
    if (!dataset) {
      display_uri = bind_data.dataset_uri;
      dataset = LanceOpenPathDataset(context, display_uri);
    }

    metrics_json = RunLanceMaintenanceOnDataset(context, bind_data, dataset.Handle(), display_uri);
    if (table_entry != nullptr) {
      LanceSyncTableIndexMetadata(context, *table_entry, display_uri, dataset.Handle());
    }
    if (alter.tracked) {
      const int64_t new_version = alter.Finish(context, table_entry->DatasetUri());
      if (bind_data.op == LanceMaintenanceOp::OPTIMIZE && new_version > alter.old_version &&
          MaintenanceMemWalCompactionExhaustive(bind_data)) {
        LanceMarkTableMaintenanceCompaction(context, table_entry->catalog,
                                            *table_entry->RegistryStore(), alter.table_id);
      }
    }
  } catch (...) {
    if (alter.tracked) {
      alter.Settle(context, table_entry->DatasetUri());
    }
    throw;
  }

  output.SetChildCardinality(1);
  output.data[0].SetValue(0, Value(op_name));
  output.data[1].SetValue(0, Value(display_uri));
  output.data[2].SetValue(0, Value(metrics_json));
}

}  // namespace

namespace {

struct TransactionGcGlobalState final : public GlobalTableFunctionState {
  bool finished = false;
};

unique_ptr<GlobalTableFunctionState> TransactionGcInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<TransactionGcGlobalState>();
}

unique_ptr<FunctionData> TransactionGcBind(ClientContext& /*unused*/,
                                           TableFunctionBindInput& /*unused*/,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  return_types = {LogicalType::VARCHAR};
  names = {Identifier("status")};
  return nullptr;
}

void TransactionGcFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  auto& state = data.global_state->Cast<TransactionGcGlobalState>();
  if (state.finished) {
    output.SetChildCardinality(0);
    return;
  }
  state.finished = true;
  CheckLanceStatementIsAutoCommit(context);
  if (MetadataStoreConfigured(context)) {
    LanceRunTransactionGc(context, GetMetadataStore(context));
  }
  output.SetChildCardinality(1);
  output.data[0].SetValue(0, Value("ok"));
}

TableFunction HyleonTransactionGcTableFunction() {
  return {"hyleon_transaction_gc", {}, TransactionGcFunc, TransactionGcBind, TransactionGcInit};
}

}  // namespace

enum class LanceMaintenanceStmtKind : uint8_t {
  OPTIMIZE = 1,
  VACUUM = 2,
};

struct LanceMaintenanceParseData final : public ParserExtensionParseData {
  explicit LanceMaintenanceParseData(LanceMaintenanceStmtKind kind_p) : kind(kind_p) {}

  LanceMaintenanceStmtKind kind;
  bool all_tables = false;
  bool target_is_path = false;
  string dataset_uri;
  string target_sql;
  string options_json;
  string index_name;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto out = make_uniq<LanceMaintenanceParseData>(kind);
    out->all_tables = all_tables;
    out->target_is_path = target_is_path;
    out->dataset_uri = dataset_uri;
    out->target_sql = target_sql;
    out->options_json = options_json;
    out->index_name = index_name;
    return out;
  }

  [[nodiscard]] string ToString() const override {
    switch (kind) {
      case LanceMaintenanceStmtKind::OPTIMIZE:
        if (all_tables) {
          return "OPTIMIZE";
        }
        return "OPTIMIZE " + target_sql;
      case LanceMaintenanceStmtKind::VACUUM:
        if (all_tables) {
          return "VACUUM";
        }
        return "VACUUM " + target_sql;
      default:
        return "LANCE MAINTENANCE";
    }
  }
};

ParserExtensionPlanResult LanceMaintenancePlan([[maybe_unused]] ParserExtensionInfo* info,
                                               ClientContext& context,
                                               unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<LanceMaintenanceParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("LanceMaintenancePlan received unexpected parse data");
  }
  string target;
  if (!parse_data->all_tables) {
    if (parse_data->target_is_path) {
      target = parse_data->dataset_uri;
    } else {
      const auto qname =
          LanceQualifyTableName(context, QualifiedName::Parse(parse_data->target_sql));
      target = LanceQualifiedNameText(qname);
    }
  }

  const Value target_parameter =
      parse_data->all_tables ? Value(LogicalType::VARCHAR) : Value(target);

  ParserExtensionPlanResult result;
  switch (parse_data->kind) {
    case LanceMaintenanceStmtKind::OPTIMIZE:
      result.function = LanceInternalCompactTableFunction();
      result.parameters = {target_parameter, Value(parse_data->options_json)};
      result.return_type = StatementReturnType::QUERY_RESULT;
      break;
    case LanceMaintenanceStmtKind::VACUUM:
      result.function = LanceInternalCleanupTableFunction();
      result.parameters = {target_parameter, Value(parse_data->options_json)};
      result.return_type = StatementReturnType::QUERY_RESULT;
      break;
    default:
      throw InternalException("unknown maintenance statement kind");
  }
  return result;
}

void RegisterLanceMaintenance(ExtensionLoader& loader) {
  loader.RegisterFunction(LanceInternalCompactTableFunction());
  loader.RegisterFunction(LanceInternalCleanupTableFunction());
  loader.RegisterFunction(HyleonTransactionGcTableFunction());
}

namespace {

ParserExtension LanceMaintenanceParserExtension() {
  return physical_ai::StatementParserExtension(LanceMaintenancePlan);
}

}  // namespace

void InitializeLanceMaintenancePlan() {
  physical_ai::InstallStatementParserExtension(
      physical_ai::StatementParserExtension(LanceMaintenancePlan), LanceMaintenancePlan);
}

namespace {

ParseResult& HyleonMaintenanceAlternative(ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return list.Child<ChoiceParseResult>(0).GetResult();
}

string HyleonMaintenanceOptionValueJson(const string& key, const ParsedExpression& value) {
  if (value.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
    const auto& column = value.Cast<ColumnRefExpression>();
    if (column.IsQualified()) {
      throw ParserException("WITH option \"%s\" must be a constant value", key);
    }
    return physical_ai::JsonQuote(column.GetColumnName().GetIdentifierName());
  }
  if (value.GetExpressionClass() != ExpressionClass::CONSTANT) {
    throw ParserException("WITH option \"%s\" must be a constant value", key);
  }
  const auto literal = value.Cast<ConstantExpression>().GetLiteral().ToValue();
  if (literal.IsNull()) {
    throw ParserException("WITH option \"%s\" requires a value", key);
  }
  if (literal.type().id() == LogicalTypeId::BOOLEAN) {
    return std::string(hyleon::pgwire::BoolText(literal.GetValue<bool>()));
  }
  if (literal.type().IsNumeric()) {
    return literal.ToString();
  }
  if (literal.type().id() != LogicalTypeId::VARCHAR) {
    throw ParserException("WITH option \"%s\" is not a supported value", key);
  }
  return physical_ai::JsonQuote(literal.GetValue<string>());
}

string HyleonMaintenanceOptionsJson(
    const case_insensitive_map_t<unique_ptr<ParsedExpression>>& options,
    const string& extra_key = string(), const string& extra_value_json = string()) {
  string json = "{";
  bool first = true;
  for (const auto& option : options) {
    if (hyleon::pgwire::EqualFold(option.first, "fragment_filter")) {
      throw ParserException("WITH option \"fragment_filter\" is reserved");
    }
    if (!extra_key.empty() && hyleon::pgwire::EqualFold(option.first, extra_key)) {
      throw ParserException("%s conflicts with WITH option \"%s\"", extra_key, option.first);
    }
    physical_ai::JsonAppendObjectField(
        json, first, option.first, HyleonMaintenanceOptionValueJson(option.first, *option.second));
  }
  if (!extra_key.empty()) {
    physical_ai::JsonAppendObjectField(json, first, extra_key, extra_value_json);
  }
  if (first) {
    return {};
  }
  json.push_back('}');
  return json;
}

arena_ptr<TransformResultValue> FinalizeHyleonMaintenanceTarget(PEGTransformer& transformer,
                                                                ParseResult& parse_result) {
  auto& choice = HyleonMaintenanceAlternative(parse_result);
  if (choice.Name() == "StringLiteral") {
    auto path = transformer.Transform<string>(choice);
    return transformer.MakeResult<pair<string, bool>>(std::make_pair(std::move(path), true));
  }
  auto table = transformer.Transform<unique_ptr<BaseTableRef>>(choice);
  return transformer.MakeResult<pair<string, bool>>(
      std::make_pair(table->GetQualifiedName().ToString(), false));
}

pair<string, bool> ParseHyleonFragmentsClause(PEGTransformer& transformer,
                                              ParseResult& parse_result) {
  auto& choice = HyleonMaintenanceAlternative(parse_result);
  auto& list = choice.Cast<ListParseResult>();
  if (choice.Name() == "HyleonFragmentListClause") {
    auto& items = list.Child<OptionalParseResult>(2);
    string json = "[";
    bool first = true;
    if (items.HasResult()) {
      for (auto& item : PEGTransformerFactory::ExtractParseResultsFromList(items.GetResult())) {
        auto literal = transformer.Transform<unique_ptr<ParsedExpression>>(item.get());
        int64_t fragment_id = 0;
        if (!literal->Cast<ConstantExpression>().GetLiteral().TryGetInt64(fragment_id)) {
          throw ParserException("FRAGMENTS list entries must be integer literals");
        }
        json += physical_ai::JsonArrayElementPrefix(first, false);
        json += std::to_string(fragment_id);
      }
    }
    return {json + "]", true};
  }
  auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(2));
  return {physical_ai::JsonQuote(expression->ToString()), false};
}

void SetHyleonMaintenanceTarget(LanceMaintenanceParseData& data, const pair<string, bool>& target) {
  data.target_is_path = target.second;
  if (target.second) {
    data.dataset_uri = target.first;
  } else {
    data.target_sql = target.first;
  }
}

arena_ptr<TransformResultValue> FinalizeHyleonOptimize(PEGTransformer& transformer,
                                                       ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& body = list.Child<OptionalParseResult>(1);
  if (!body.HasResult()) {
    auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::OPTIMIZE);
    data->all_tables = true;
    return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                          std::move(data));
  }
  auto& alternative = HyleonMaintenanceAlternative(body.GetResult());
  const auto& name = alternative.Name();
  if (name == "HyleonOptimizeIndexRemoved") {
    throw ParserException(
        "OPTIMIZE INDEX was removed: use CREATE INDEX <index> WITH (mode = "
        "'append'|'merge'|'retrain'|'consolidate')");
  }
  if (name == "HyleonOptimizeWithOnly") {
    throw ParserException("OPTIMIZE takes WITH (...) only with a target");
  }
  if (name == "HyleonOptimizeTableOnly") {
    throw ParserException("expected dataset path or table identifier");
  }
  auto& fields = alternative.Cast<ListParseResult>();
  if (name == "HyleonOptimizeFragmentedTargetClause") {
    auto target = transformer.Transform<pair<string, bool>>(fields, 1);
    auto clause = ParseHyleonFragmentsClause(transformer, fields.GetChild(2));
    case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
    transformer.TransformOptional(fields, 3, options);
    auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::OPTIMIZE);
    SetHyleonMaintenanceTarget(*data, target);
    data->options_json = HyleonMaintenanceOptionsJson(
        options, clause.second ? "fragments" : "fragment_filter", clause.first);
    return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                          std::move(data));
  }
  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(fields, 2, options);
  auto target = transformer.Transform<pair<string, bool>>(fields, 1);
  auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::OPTIMIZE);
  SetHyleonMaintenanceTarget(*data, target);
  data->options_json = HyleonMaintenanceOptionsJson(options);
  return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonVacuum(PEGTransformer& transformer,
                                                     ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& body = list.Child<OptionalParseResult>(1);
  if (!body.HasResult()) {
    auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::VACUUM);
    data->all_tables = true;
    return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                          std::move(data));
  }
  auto& alternative = HyleonMaintenanceAlternative(body.GetResult());
  const auto& name = alternative.Name();
  if (name == "HyleonVacuumFull") {
    throw ParserException("VACUUM FULL is gone: run OPTIMIZE <target>");
  }
  if (name == "HyleonVacuumWithOnly") {
    throw ParserException("VACUUM takes WITH (...) only with a target");
  }
  if (name == "HyleonVacuumParens" || name == "HyleonVacuumUnsupported" ||
      name == "HyleonVacuumTableOnly") {
    throw ParserException("expected dataset path or table identifier");
  }
  auto& fields = alternative.Cast<ListParseResult>();
  auto target = transformer.Transform<pair<string, bool>>(fields, 1);
  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(fields, 2, options);
  auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::VACUUM);
  SetHyleonMaintenanceTarget(*data, target);
  data->options_json = HyleonMaintenanceOptionsJson(options);
  return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                        std::move(data));
}

}  // namespace

vector<GrammarChange> HyleonMaintenanceGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(
      GrammarChange::AddRule("HyleonMaintenanceTarget <- StringLiteral / BaseTableName",
                             StartHyleonRule<FinalizeHyleonMaintenanceTarget>));
  changes.push_back(GrammarChange::AddRule("HyleonOptimizeIndexRemoved <- 'INDEX' + WithList?"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonFragmentListClause <- 'FRAGMENTS' '[' List(NumberLiteral)? ']'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonFragmentWhereClause <- 'FRAGMENTS' 'WHERE' Expression"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeFragmentsClause <- HyleonFragmentListClause / "
                             "HyleonFragmentWhereClause"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeFragmentedTargetClause <- 'TABLE'? "
                             "HyleonMaintenanceTarget "
                             "HyleonOptimizeFragmentsClause WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeTargetClause <- 'TABLE'? "
                             "HyleonMaintenanceTarget WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeWithOnly <- 'WITH' Parens(List(RelOption))"));
  changes.push_back(GrammarChange::AddRule("HyleonOptimizeTableOnly <- 'TABLE'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeBody <- HyleonOptimizeIndexRemoved / "
                             "HyleonOptimizeFragmentedTargetClause / "
                             "HyleonOptimizeTargetClause / HyleonOptimizeWithOnly / "
                             "HyleonOptimizeTableOnly"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeStatement <- 'OPTIMIZE' HyleonOptimizeBody?",
                             StartHyleonRule<FinalizeHyleonOptimize>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonOptimizeStatement"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumFull <- 'FULL' HyleonMaintenanceTarget? WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumParens <- Parens(List(RelOption)) WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumEngineOption <- 'VERBOSE' / 'FREEZE' / 'ANALYZE'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumUnsupported <- HyleonVacuumEngineOption+ "
                             "HyleonMaintenanceTarget? WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumTargetClause <- 'TABLE'? "
                             "HyleonMaintenanceTarget WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumWithOnly <- 'WITH' Parens(List(RelOption))"));
  changes.push_back(GrammarChange::AddRule("HyleonVacuumTableOnly <- 'TABLE'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumBody <- HyleonVacuumFull / "
                             "HyleonVacuumParens / HyleonVacuumUnsupported / "
                             "HyleonVacuumTargetClause / HyleonVacuumWithOnly "
                             "/ HyleonVacuumTableOnly"));
  changes.push_back(GrammarChange::AddRule("HyleonVacuumStatement <- 'VACUUM' HyleonVacuumBody?",
                                           StartHyleonRule<FinalizeHyleonVacuum>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonVacuumStatement"));
  return changes;
}

}  // namespace duckdb
