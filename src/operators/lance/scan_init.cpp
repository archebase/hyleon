#include <cstdint>
#include "duckdb.hpp"

#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"

#include <chrono>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/comment_on_column_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "duckdb/hyleon/extension/integer_value.hpp"
#include "duckdb/hyleon/extension/named_arguments.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/operators/lance/exec_ir.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/logical_exec.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include "detail/scan_internal.hpp"

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::operators::lance {

static constexpr uint64_t kDeferredAvgBytesThreshold = 1024;

void LanceBuildScanColumns(LanceScanGlobalState& scan_state, const LanceScanBindData& bind_data,
                           TableFunctionInitInput& input) {
  scan_state.projection_ids = input.projection_ids;
  auto rowid_internal_index = NumericCast<column_t>(bind_data.types.size());

  scan_state.scanned_types.reserve(input.column_ids.size());
  scan_state.output_to_scan_converted_idx.reserve(input.column_ids.size());
  scan_state.output_is_duckdb_rowid.reserve(input.column_ids.size());
  scan_state.output_is_empty.reserve(input.column_ids.size());

  unordered_map<column_t, idx_t> scan_idx_by_col_id;
  scan_idx_by_col_id.reserve(input.column_ids.size());
  auto add_scan_column = [&](column_t col_id, const string& name,
                             const LogicalType& type) -> idx_t {
    auto it = scan_idx_by_col_id.find(col_id);
    if (it != scan_idx_by_col_id.end()) {
      return it->second;
    }
    auto idx = scan_state.scan_column_ids.size();
    scan_state.scan_column_ids.push_back(col_id);
    scan_state.scan_column_names.push_back(name);
    scan_state.scan_converted_types.push_back(type);
    scan_idx_by_col_id.emplace(col_id, idx);
    return idx;
  };

  for (auto col_id : input.column_ids) {
    if (col_id == COLUMN_IDENTIFIER_EMPTY) {
      scan_state.scanned_types.push_back(LogicalType::BOOLEAN);
      scan_state.output_to_scan_converted_idx.push_back(DConstants::INVALID_INDEX);
      scan_state.output_is_duckdb_rowid.push_back(false);
      scan_state.output_is_empty.push_back(true);
      continue;
    }

    if (col_id == COLUMN_IDENTIFIER_ROW_ID) {
      auto scan_idx =
          add_scan_column(rowid_internal_index, kLanceRowIdColumnName, LogicalType::UBIGINT);
      scan_state.scanned_types.push_back(LogicalType::ROW_TYPE);
      scan_state.output_to_scan_converted_idx.push_back(scan_idx);
      scan_state.output_is_duckdb_rowid.push_back(true);
      scan_state.output_is_empty.push_back(false);
      continue;
    }

    if (IsLanceVirtualRowIdColumnId(col_id)) {
      auto scan_idx =
          add_scan_column(rowid_internal_index, kLanceRowIdColumnName, LogicalType::UBIGINT);
      scan_state.scanned_types.push_back(LogicalType::UBIGINT);
      scan_state.output_to_scan_converted_idx.push_back(scan_idx);
      scan_state.output_is_duckdb_rowid.push_back(false);
      scan_state.output_is_empty.push_back(false);
      continue;
    }

    if (col_id >= bind_data.types.size() || col_id >= bind_data.names.size()) {
      throw IOException("Invalid column id in projection");
    }
    auto scan_idx = add_scan_column(col_id, bind_data.names[col_id], bind_data.types[col_id]);
    scan_state.scanned_types.push_back(bind_data.types[col_id]);
    scan_state.output_to_scan_converted_idx.push_back(scan_idx);
    scan_state.output_is_duckdb_rowid.push_back(false);
    scan_state.output_is_empty.push_back(false);
  }
  if (bind_data.mem_wal_enabled && scan_state.scan_column_names.empty() &&
      !bind_data.names.empty()) {
    add_scan_column(static_cast<column_t>(0), bind_data.names[0], bind_data.types[0]);
  }
}

void LanceApplySamplingAndFilterPushdown(LanceScanGlobalState& scan_state,
                                         const LanceScanBindData& bind_data,
                                         TableFunctionInitInput& input,
                                         const vector<string>& runtime_filter_parts) {
  if (!bind_data.mem_wal_enabled && input.sample_options &&
      input.sample_options->method == SampleMethod::SYSTEM_SAMPLE &&
      input.sample_options->is_percentage) {
    scan_state.sampling_pushed_down = true;
    scan_state.sample_percentage =
        input.sample_options->sample_size.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
    scan_state.sample_seed = input.sample_options->GetSeed();
    scan_state.sample_repeatable = input.sample_options->repeatable;

    scan_state.limit_offset_pushed_down = false;
    scan_state.pushed_limit = optional_idx::Invalid();
    scan_state.pushed_offset = 0;

    scan_state.filter_pushed_down = false;
    scan_state.lance_filter_ir.clear();

    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
  } else {
    auto table_filters =
        BuildLanceTableFilterIRParts(bind_data.names, bind_data.types, input, false);
    vector<string> extra_parts = bind_data.lance_pushed_filter_ir_parts;
    extra_parts.insert(extra_parts.end(), runtime_filter_parts.begin(), runtime_filter_parts.end());
    LanceStreamApplyFilterIR(table_filters, extra_parts, false, scan_state.lance_filter_ir,
                             scan_state.filter_pushed_down);
    scan_state.pushed_predicates = std::move(table_filters.pushed_predicates);
    scan_state.pushed_predicates.insert(scan_state.pushed_predicates.end(),
                                        bind_data.pushed_predicates.begin(),
                                        bind_data.pushed_predicates.end());
    scan_state.rejected_predicates = std::move(table_filters.rejected_predicates);
  }
}

bool ReplaceParameterExpressions(unique_ptr<Expression>& expr) {
  if (!expr) {
    return false;
  }
  if (expr->GetExpressionType() == ExpressionType::VALUE_PARAMETER) {
    const auto& parameter = expr->Cast<BoundParameterExpression>();
    if (!parameter.ParameterData() || parameter.ParameterData()->GetValue().IsNull()) {
      return false;
    }
    expr = make_uniq<BoundConstantExpression>(parameter.ParameterData()->GetValue());
    return true;
  }
  bool ok = true;
  ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression>& child) {
    if (ok && !ReplaceParameterExpressions(child)) {
      ok = false;
    }
  });
  return ok;
}

vector<string> BuildRuntimeParameterFilterParts(const LanceScanBindData& bind_data) {
  vector<string> parts;
  if (bind_data.parameter_filters.empty()) {
    return parts;
  }
  for (const auto& filter : bind_data.parameter_filters) {
    if (!filter) {
      continue;
    }
    auto folded = filter->Copy();
    if (!ReplaceParameterExpressions(folded)) {
      continue;
    }
    string filter_ir;
    if (TryBuildLanceExprFilterIRForColumns(bind_data.parameter_filter_column_ids,
                                            bind_data.parameter_filter_table_index, bind_data.names,
                                            bind_data.types, false, *folded, filter_ir)) {
      parts.push_back(std::move(filter_ir));
    }
  }
  return parts;
}

bool LanceApplyTakeRowIdsScan(LanceScanGlobalState& scan_state,
                              const LanceScanBindData& bind_data) {
  if (bind_data.take_row_ids.empty()) {
    return false;
  }
  if (scan_state.sampling_pushed_down) {
    return true;
  }
  if (bind_data.limit_offset_pushed_down) {
    throw IOException("Lance point lookup does not support limit/offset pushdown");
  }
  scan_state.lance_filter_ir.clear();
  scan_state.filter_pushed_down = false;
  scan_state.pushed_predicates.clear();
  scan_state.rejected_predicates.clear();
  scan_state.use_dataset_scanner = true;
  scan_state.use_dataset_take = true;
  scan_state.max_threads = 1;
  scan_state.take_row_ids = bind_data.take_row_ids;
  return true;
}

bool LanceApplyRowIdPointLookupScan(LanceScanGlobalState& scan_state,
                                    const LanceScanBindData& bind_data,
                                    TableFunctionInitInput& input) {
  idx_t row_id_col_idx = DConstants::INVALID_INDEX;
  for (idx_t i = 0; i < bind_data.names.size(); i++) {
    if (bind_data.names[i] == kLanceRowIdColumnName) {
      row_id_col_idx = i;
      break;
    }
  }
  if (row_id_col_idx == DConstants::INVALID_INDEX || !input.filters ||
      !TryExtractTakeRowIdsFromFilters(*input.filters, row_id_col_idx, scan_state.take_row_ids)) {
    return false;
  }
  if (scan_state.sampling_pushed_down) {
    scan_state.take_row_ids.clear();
    return false;
  }
  if (bind_data.limit_offset_pushed_down) {
    throw IOException("Lance point lookup does not support limit/offset pushdown");
  }
  scan_state.lance_filter_ir.clear();
  scan_state.filter_pushed_down = false;
  scan_state.pushed_predicates.clear();
  scan_state.rejected_predicates.clear();
  scan_state.use_dataset_scanner = true;
  scan_state.use_dataset_take = true;
  scan_state.max_threads = 1;
  return true;
}

bool LanceApplyCountOnlyScan(LanceScanGlobalState& scan_state, const LanceScanBindData& bind_data,
                             TableFunctionInitInput& input) {
  if (!scan_state.scan_column_names.empty() || (input.filters && input.filters->HasFilters()) ||
      !scan_state.lance_filter_ir.empty()) {
    return false;
  }
  auto counted = LanceScanRowCount(bind_data);
  if (!counted.IsValid()) {
    throw IOException("Failed to count Lance rows" + LanceFormatErrorSuffix());
  }
  auto rows = NumericCast<int64_t>(counted.GetIndex());
  if (scan_state.sampling_pushed_down) {
    auto pct = scan_state.sample_percentage / 100.0;
    pct = MaxValue<double>(0.0, MinValue<double>(1.0, pct));
    rows = static_cast<int64_t>(std::floor(static_cast<double>(rows) * pct));
  }
  scan_state.count_only = true;
  auto total_rows = NumericCast<idx_t>(rows);
  if (scan_state.limit_offset_pushed_down) {
    if (scan_state.pushed_offset >= total_rows) {
      scan_state.count_only_total_rows = 0;
    } else {
      auto remaining = total_rows - scan_state.pushed_offset;
      if (scan_state.pushed_limit.IsValid()) {
        scan_state.count_only_total_rows =
            MinValue<idx_t>(remaining, scan_state.pushed_limit.GetIndex());
      } else {
        scan_state.count_only_total_rows = remaining;
      }
    }
  } else {
    scan_state.count_only_total_rows = total_rows;
  }
  scan_state.max_threads = 1;
  return true;
}

namespace {

unordered_set<string> LanceDeferredFilterColumns(const LanceScanBindData& bind_data,
                                                 TableFunctionInitInput& input) {
  unordered_set<string> filter_referenced_columns;
  for (auto& it : *input.filters) {
    auto scan_col_idx = it.GetIndex();
    if (scan_col_idx < input.column_ids.size()) {
      auto col_id = input.column_ids[scan_col_idx];
      if (col_id < bind_data.names.size()) {
        filter_referenced_columns.insert(bind_data.names[col_id]);
      }
    }
  }
  return filter_referenced_columns;
}

unordered_set<string> LanceDeferredHeavyColumns(const LanceScanBindData& bind_data,
                                                const LanceScanGlobalState& scan_state) {
  unordered_set<string> heavy_columns;
  auto counted_rows = LanceScanRowCount(bind_data);
  const int64_t total_rows = counted_rows.IsValid() ? NumericCast<int64_t>(counted_rows.GetIndex())
                                                    : static_cast<int64_t>(-1);
  if (total_rows <= 0) {
    return heavy_columns;
  }
  size_t stats_len = 0;
  auto* stats = LanceListNamedFieldStats(bind_data.dataset, stats_len);
  const std::span<const LanceNamedFieldStats> field_stats(stats, stats_len);
  unordered_set<string> stats_covered;
  for (size_t i = 0; i < stats_len; i++) {
    if (field_stats[i].name == nullptr) {
      continue;
    }
    string const col_name = field_stats[i].name;
    stats_covered.insert(col_name);
    auto avg_bytes = field_stats[i].bytes_on_disk / static_cast<uint64_t>(total_rows);
    if (avg_bytes > kDeferredAvgBytesThreshold) {
      heavy_columns.insert(col_name);
    }
  }
  lance_free_named_field_stats_list(stats, stats_len);
  for (idx_t ci = 0; ci < scan_state.scan_column_names.size(); ci++) {
    const auto& name = scan_state.scan_column_names[ci];
    if (!stats_covered.contains(name) &&
        IsLikelyHeavyColumnType(scan_state.scan_converted_types[ci])) {
      heavy_columns.insert(name);
    }
  }
  return heavy_columns;
}

void LanceDeferredSplitScanColumns(LanceScanGlobalState& scan_state,
                                   const LanceScanBindData& bind_data,
                                   const unordered_set<idx_t>& heavy_scan_indices) {
  scan_state.deferred_materialization = true;

  vector<column_t> new_scan_column_ids;
  vector<string> new_scan_column_names;
  vector<LogicalType> new_scan_converted_types;
  unordered_map<idx_t, idx_t> old_to_new_scan_idx;
  unordered_map<idx_t, idx_t> old_to_deferred_idx;

  for (idx_t i = 0; i < scan_state.scan_column_names.size(); i++) {
    if (heavy_scan_indices.contains(i)) {
      auto deferred_idx = scan_state.deferred_column_names.size();
      old_to_deferred_idx[i] = deferred_idx;
      scan_state.deferred_column_names.push_back(scan_state.scan_column_names[i]);
      scan_state.deferred_column_types.push_back(scan_state.scan_converted_types[i]);
      continue;
    }
    auto new_idx = new_scan_column_names.size();
    old_to_new_scan_idx[i] = new_idx;
    new_scan_column_ids.push_back(scan_state.scan_column_ids[i]);
    new_scan_column_names.push_back(scan_state.scan_column_names[i]);
    new_scan_converted_types.push_back(scan_state.scan_converted_types[i]);
  }

  bool has_rowid = false;
  for (idx_t i = 0; i < new_scan_column_names.size(); i++) {
    if (new_scan_column_names[i] == kLanceRowIdColumnName) {
      has_rowid = true;
      scan_state.rowid_scan_converted_idx = i;
      break;
    }
  }
  if (!has_rowid) {
    scan_state.rowid_scan_converted_idx = new_scan_column_names.size();
    auto rowid_col_id = NumericCast<column_t>(bind_data.types.size());
    new_scan_column_ids.push_back(rowid_col_id);
    new_scan_column_names.push_back(kLanceRowIdColumnName);
    new_scan_converted_types.push_back(LogicalType::UBIGINT);
  }

  scan_state.scan_column_ids = std::move(new_scan_column_ids);
  scan_state.scan_column_names = std::move(new_scan_column_names);
  scan_state.scan_converted_types = std::move(new_scan_converted_types);

  scan_state.output_to_deferred_idx.resize(scan_state.output_to_scan_converted_idx.size(),
                                           DConstants::INVALID_INDEX);
  for (idx_t i = 0; i < scan_state.output_to_scan_converted_idx.size(); i++) {
    auto old_idx = scan_state.output_to_scan_converted_idx[i];
    if (old_idx == DConstants::INVALID_INDEX) {
      continue;
    }
    auto it_new = old_to_new_scan_idx.find(old_idx);
    if (it_new != old_to_new_scan_idx.end()) {
      scan_state.output_to_scan_converted_idx[i] = it_new->second;
    } else {
      scan_state.output_to_scan_converted_idx[i] = DConstants::INVALID_INDEX;
      auto it_def = old_to_deferred_idx.find(old_idx);
      if (it_def != old_to_deferred_idx.end()) {
        scan_state.output_to_deferred_idx[i] = it_def->second;
      }
    }
  }
}

}

void LanceApplyDeferredMaterialization(ClientContext& context, LanceScanGlobalState& scan_state,
                                       const LanceScanBindData& bind_data,
                                       TableFunctionInitInput& input) {
  if (bind_data.mem_wal_enabled || scan_state.sampling_pushed_down ||
      scan_state.filter_pushed_down || scan_state.scan_column_names.empty() || !input.filters ||
      !input.filters->HasFilters() || !LanceDeferredMaterializationEnabled(context)) {
    return;
  }

  const auto filter_referenced_columns = LanceDeferredFilterColumns(bind_data, input);
  auto heavy_columns = LanceDeferredHeavyColumns(bind_data, scan_state);

  for (const auto& name : filter_referenced_columns) {
    heavy_columns.erase(name);
  }
  heavy_columns.erase(kLanceRowIdColumnName);

  unordered_set<idx_t> heavy_scan_indices;
  for (idx_t i = 0; i < scan_state.scan_column_names.size(); i++) {
    if (heavy_columns.contains(scan_state.scan_column_names[i])) {
      heavy_scan_indices.insert(i);
    }
  }

  if (heavy_scan_indices.empty()) {
    return;
  }
  LanceDeferredSplitScanColumns(scan_state, bind_data, heavy_scan_indices);
}

bool LanceApplyDatasetScannerEarlyExit(LanceScanGlobalState& scan_state,
                                       const LanceScanBindData& bind_data,
                                       TableFunctionInitInput& input) {
  if (!scan_state.sampling_pushed_down && bind_data.limit_offset_pushed_down) {
    if (input.filters && input.filters->HasFilters() && !scan_state.filter_pushed_down) {
      throw IOException("Lance limit/offset pushdown requires filter pushdown");
    }
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return true;
  }
  if (scan_state.sampling_pushed_down) {
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return true;
  }
  return false;
}

namespace {

void LanceInsertFilteredColumn(const LanceScanBindData& bind_data, TableFunctionInitInput& input,
                               column_t scan_col_idx, unordered_set<string>& filtered_columns) {
  string filtered_path;
  if (scan_col_idx < input.column_indexes.size() &&
      TryBuildLanceColumnIndexPath(bind_data.names, bind_data.types,
                                   input.column_indexes[scan_col_idx], filtered_path)) {
    filtered_columns.insert(std::move(filtered_path));
    return;
  }
  auto col_id = input.column_ids[scan_col_idx];
  if (col_id < bind_data.names.size()) {
    filtered_columns.insert(bind_data.names[col_id]);
  }
}

}

bool LanceHasScalarIndexedFilterColumn(const LanceScanBindData& bind_data,
                                       TableFunctionInitInput& input) {
  unordered_set<string> filtered_columns;
  if (input.filters) {
    for (auto& it : *input.filters) {
      auto scan_col_idx = it.GetIndex();
      if (scan_col_idx < input.column_ids.size()) {
        LanceInsertFilteredColumn(bind_data, input, scan_col_idx, filtered_columns);
      }
    }
  }

  if (filtered_columns.empty()) {
    return false;
  }
  size_t indexed_cols_len = 0;
  auto* indexed_cols_ptr =
      lance_dataset_list_scalar_indexed_columns(bind_data.dataset, &indexed_cols_len);
  if (indexed_cols_ptr == nullptr) {
    throw IOException("Failed to list the scalar indexed columns of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  const std::span<char*> indexed_cols(indexed_cols_ptr, indexed_cols_len);
  bool has_indexed_filter = false;
  for (size_t i = 0; i < indexed_cols_len; i++) {
    if ((indexed_cols[i] != nullptr) && filtered_columns.contains(indexed_cols[i])) {
      has_indexed_filter = true;
      break;
    }
  }
  lance_free_scalar_indexed_columns(indexed_cols_ptr, indexed_cols_len);
  return has_indexed_filter;
}

void LanceInitFragmentParallelism(ClientContext& context, LanceScanGlobalState& scan_state,
                                  const LanceScanBindData& bind_data) {
  size_t ffi_fragment_count = 0;
  auto* fragments_ptr = lance_dataset_list_fragments(bind_data.dataset, &ffi_fragment_count);
  if (fragments_ptr == nullptr) {
    throw IOException("Failed to list Lance fragments" + LanceFormatErrorSuffix());
  }
  const std::span<const uint64_t> fragments(fragments_ptr, ffi_fragment_count);
  scan_state.fragment_ids.assign(fragments.begin(), fragments.end());
  lance_free_fragment_list(fragments_ptr, ffi_fragment_count);

  auto threads = context.db->NumberOfThreads();
  scan_state.max_threads =
      MaxValue<idx_t>(1, MinValue<idx_t>(threads, scan_state.fragment_ids.size()));
}

int64_t LanceReadaheadSetting(ClientContext& context, const char* name) {
  return duckdb::hyleon::extension::ReadOptionInteger(context, LANCE_OPTIONS(), name);
}

namespace {

constexpr idx_t kSmallFragmentScannerMinimumFragments = 256;
constexpr idx_t kSmallFragmentScannerMaxRowsPerFragment = 16;

}

void LanceApplySmallFragmentScanner(ClientContext& context, LanceScanGlobalState& scan_state,
                                    const LanceScanBindData& bind_data) {
  if (scan_state.fragment_ids.size() < kSmallFragmentScannerMinimumFragments ||
      scan_state.deferred_materialization) {
    return;
  }

  size_t stats_len = 0;
  auto* stats = LanceListFragmentStats(bind_data.dataset, stats_len);
  bool small_fragments = stats_len > 0;
  for (const auto& fragment : std::span<const LanceFragmentStats>(stats, stats_len)) {
    const int64_t num_rows = fragment.num_rows;
    if (num_rows < 0 || NumericCast<idx_t>(num_rows) > kSmallFragmentScannerMaxRowsPerFragment) {
      small_fragments = false;
      break;
    }
  }
  lance_free_fragment_stats_list(stats, stats_len);
  if (!small_fragments) {
    return;
  }

  scan_state.small_fragment_scanner = true;
  scan_state.use_dataset_scanner = true;
  scan_state.max_threads = 1;
  scan_state.fragment_readahead =
      LanceReadaheadSetting(context, kLanceOptionSmallFragmentReadahead);
}

unique_ptr<GlobalTableFunctionState> LanceScanInitGlobal(ClientContext& context,
                                                         TableFunctionInitInput& input) {
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();
  LanceAuthorizeScanRead(context, bind_data);
  auto state = make_uniq_base<GlobalTableFunctionState, LanceScanGlobalState>();
  auto& scan_state = state->Cast<LanceScanGlobalState>();
  const auto runtime_filter_parts = BuildRuntimeParameterFilterParts(bind_data);
  scan_state.started_at = std::chrono::steady_clock::now();
  scan_state.collect_metrics = QueryProfiler::Get(context).IsEnabled();
  scan_state.fragment_readahead = LanceReadaheadSetting(context, kLanceOptionFragmentReadahead);

  scan_state.limit_offset_pushed_down = bind_data.limit_offset_pushed_down;
  scan_state.pushed_limit = bind_data.pushed_limit;
  scan_state.pushed_offset = bind_data.pushed_offset;

  if (bind_data.mem_wal_enabled) {
    LanceBuildScanColumns(scan_state, bind_data, input);
    if (input.sample_options) {
      throw NotImplementedException("Lance MemWAL tables do not support sampling pushdown");
    }
    LanceApplySamplingAndFilterPushdown(scan_state, bind_data, input, runtime_filter_parts);
    if (scan_state.limit_offset_pushed_down && input.filters && input.filters->HasFilters() &&
        !scan_state.filter_pushed_down) {
      throw IOException("Lance limit/offset pushdown requires filter pushdown");
    }
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return state;
  }

  LanceBuildScanColumns(scan_state, bind_data, input);
  LanceApplySamplingAndFilterPushdown(scan_state, bind_data, input, runtime_filter_parts);

  if (LanceApplyTakeRowIdsScan(scan_state, bind_data)) {
    return state;
  }
  if (LanceApplyRowIdPointLookupScan(scan_state, bind_data, input)) {
    return state;
  }
  if (LanceApplyCountOnlyScan(scan_state, bind_data, input)) {
    return state;
  }

  LanceApplyDeferredMaterialization(context, scan_state, bind_data, input);

  if (LanceApplyDatasetScannerEarlyExit(scan_state, bind_data, input)) {
    return state;
  }

  if (!scan_state.lance_filter_ir.empty() && LanceHasScalarIndexedFilterColumn(bind_data, input)) {
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return state;
  }

  LanceInitFragmentParallelism(context, scan_state, bind_data);
  LanceApplySmallFragmentScanner(context, scan_state, bind_data);
  return state;
}

}  // namespace duckdb::hyleon::operators::lance
