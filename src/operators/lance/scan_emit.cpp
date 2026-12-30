#include <cstdint>
#include "duckdb.hpp"

#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"
#include "hyleon/common/text/bool_text.hpp"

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

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <span>
#include <utility>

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
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::operators::lance {

void CastRowIdToDuckDBRowType(Vector& src, Vector& dst, idx_t count) {
  if (count == 0) {
    return;
  }
  if (src.GetType() != LogicalType::UBIGINT || dst.GetType() != LogicalType::ROW_TYPE) {
    throw InternalException("Invalid rowid cast types");
  }

  UnifiedVectorFormat format;
  src.ToUnifiedFormat(format);
  const std::span<const uint64_t> src_data(UnifiedVectorFormat::GetData<uint64_t>(format),
                                           STANDARD_VECTOR_SIZE);

  dst.SetVectorType(VectorType::FLAT_VECTOR);
  const std::span<int64_t> dst_data(FlatVector::GetDataMutable<int64_t>(dst), count);
  auto& dst_validity = FlatVector::ValidityMutable(dst);
  dst_validity.SetAllValid(count);

  for (idx_t i = 0; i < count; i++) {
    auto idx = format.sel->get_index(i);
    if (!format.validity.RowIsValid(idx)) {
      dst_validity.SetInvalid(i);
      continue;
    }
    auto v = src_data[idx];
    if (v > NumericLimits<int64_t>::Maximum()) {
      throw InvalidInputException("Lance rowid values must fit in signed 64-bit integers");
    }
    dst_data[i] = NumericCast<int64_t>(v);
  }
}

struct LanceScanExplainOutput {
  string plan;
  string error;
};

bool TryLanceExplainDatasetScan(void* dataset, const vector<string>* columns,
                                const string* filter_ir, const optional_idx& pushed_limit,
                                idx_t pushed_offset, bool verbose, LanceScanExplainOutput& out) {
  out = {};

  if (dataset == nullptr) {
    out.error = "dataset is null";
    return false;
  }

  vector<const char*> col_ptrs =
      columns != nullptr ? LanceStringPointerArray(*columns) : vector<const char*>{};

  const uint8_t* filter_ptr = nullptr;
  idx_t filter_len = 0;
  if ((filter_ir != nullptr) && !filter_ir->empty()) {
    filter_ptr = const_data_ptr_cast(filter_ir->data());
    filter_len = NumericCast<idx_t>(filter_ir->size());
  }

  auto limit_i64 = pushed_limit.IsValid() ? NumericCast<int64_t>(pushed_limit.GetIndex())
                                          : static_cast<int64_t>(-1);
  auto offset_i64 = NumericCast<int64_t>(pushed_offset);

  const auto* plan_ptr = lance_explain_dataset_scan_ir(
      dataset, col_ptrs.empty() ? nullptr : col_ptrs.data(), col_ptrs.size(), filter_ptr,
      NumericCast<size_t>(filter_len), limit_i64, offset_i64, verbose ? 1 : 0);
  if (plan_ptr == nullptr) {
    out.error = LanceErrorRawText(LanceConsumeLastError());
    return false;
  }

  out.plan = LanceTakeFfiString(plan_ptr);
  return true;
}

[[noreturn]] void ThrowDeferredTakeFailure(const LanceScanGlobalState& global_state,
                                           const IOException& error) {
  if (global_state.pushed_predicates.empty()) {
    throw error;
  }
  ThrowLancePushedPredicateFailure(global_state.pushed_predicates, error);
}

shared_ptr<ArrowArrayWrapper> TakeDeferredArrowBatch(ClientContext& context,
                                                     const LanceScanBindData& bind_data,
                                                     const LanceScanGlobalState& global_state,
                                                     const vector<uint64_t>& row_ids,
                                                     ArrowTableSchema& take_table) {
  vector<const char*> col_ptrs = LanceStringPointerArray(global_state.deferred_column_names);
  auto* take_stream = lance_create_dataset_take_stream(
      bind_data.dataset, row_ids.data(), row_ids.size(), col_ptrs.data(), col_ptrs.size(), false);
  if (take_stream == nullptr) {
    throw IOException("Failed to create deferred take stream" + LanceFormatErrorSuffix());
  }

  auto first = LanceReadStreamNext(take_stream);
  const auto extra = first.IsError() ? LanceStreamNextOutcome() : LanceReadStreamNext(take_stream);
  lance_close_stream(take_stream);
  if (first.IsEnd()) {
    throw InternalException("Deferred take returned no batch (expected one)");
  }
  if (first.IsError()) {
    ThrowDeferredTakeFailure(global_state,
                             IOException("Failed to read the deferred Lance take batch: " +
                                         LanceDescribeStreamNextFailure(first)));
  }
  if (extra.IsBatch()) {
    lance_free_batch(first.batch);
    lance_free_batch(extra.batch);
    throw InternalException("Deferred take returned multiple batches (expected one)");
  }

  OwnedArrowBatch batch;
  auto chunk = make_shared_ptr<ArrowArrayWrapper>();
  std::memset(&chunk->arrow_array, 0, sizeof(chunk->arrow_array));
  std::memset(&batch.schema.arrow_schema, 0, sizeof(batch.schema.arrow_schema));
  try {
    if (lance_batch_to_arrow(first.batch, &chunk->arrow_array, &batch.schema.arrow_schema) != 0) {
      throw IOException("Failed to export the deferred Lance take batch" +
                        LanceFormatErrorSuffix());
    }
  } catch (...) {
    lance_free_batch(first.batch);
    throw;
  }
  lance_free_batch(first.batch);
  batch.chunk = std::move(chunk);
  if (extra.IsError()) {
    ThrowDeferredTakeFailure(global_state,
                             IOException("Failed to read the deferred Lance take batch: " +
                                         LanceDescribeStreamNextFailure(extra)));
  }

  batch.CoerceLanceColumns();

  ArrowTableFunction::PopulateArrowTableSchema(context, take_table, batch.Schema());
  return batch.chunk;
}

void LanceFillDeferredColumns(ClientContext& context, const LanceScanBindData& bind_data,
                              LanceScanGlobalState& global_state, LanceScanLocalState& local_state,
                              DataChunk& target, idx_t pre_filter_size) {
  auto surviving_count = target.size();
  if (surviving_count == 0) {
    return;
  }

  auto rowid_idx = global_state.rowid_scan_converted_idx;
  auto& rowid_vec = local_state.scan_converted.data[rowid_idx];
  const std::span<const uint64_t> rowid_data(FlatVector::GetData<uint64_t>(rowid_vec),
                                             STANDARD_VECTOR_SIZE);
  if (rowid_data.data() == nullptr) {
    throw InternalException("Deferred Lance materialization requires a materialized rowid column");
  }

  vector<uint64_t> row_ids(surviving_count);
  bool const filter_sliced = !local_state.filter_pushed_down && surviving_count < pre_filter_size;
  for (idx_t i = 0; i < surviving_count; i++) {
    row_ids[i] = filter_sliced ? rowid_data[local_state.filter_sel.get_index(i)] : rowid_data[i];
  }

  ArrowTableSchema take_table;
  auto take_arrow = TakeDeferredArrowBatch(context, bind_data, global_state, row_ids, take_table);

  auto saved_chunk = local_state.chunk;
  auto saved_offset = local_state.chunk_offset;
  auto saved_column_ids = local_state.column_ids;

  auto restore_state = [&]() {
    local_state.chunk = saved_chunk;
    local_state.chunk_offset = saved_offset;
    local_state.column_ids = saved_column_ids;
  };

  local_state.chunk = std::move(take_arrow);
  local_state.chunk_offset = 0;
  local_state.column_ids.clear();
  for (idx_t i = 0; i < global_state.deferred_column_names.size(); i++) {
    local_state.column_ids.push_back(NumericCast<column_t>(i));
  }

  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      local_state.deferred_converted.Reset();
      DropStaleVectorTypes(local_state.deferred_converted);
      local_state.deferred_converted.SetChildCardinality(surviving_count);
      ArrowTableFunction::ArrowToDuckDB(local_state, take_table.GetColumns(),
                                        local_state.deferred_converted);
      if (global_state.collect_metrics) {
        global_state.bytes_decoded.fetch_add(local_state.deferred_converted.GetDataSize());
      }
    } catch (...) {
      restore_state();
      throw;
    }
  });

  local_state.deferred_arrow_owner = local_state.chunk;
  restore_state();

  for (idx_t i = 0; i < target.ColumnCount(); i++) {
    auto deferred_idx = global_state.output_to_deferred_idx[i];
    if (deferred_idx == DConstants::INVALID_INDEX) {
      continue;
    }
    if (deferred_idx >= local_state.deferred_converted.ColumnCount()) {
      throw InternalException("Deferred column index out of range");
    }
    target.data[i].Reference(local_state.deferred_converted.data[deferred_idx]);
  }
}

void FillLanceScanOutputFromConverted(LanceScanGlobalState& global_state,
                                      LanceScanLocalState& local_state, idx_t output_size,
                                      DataChunk& target) {
  if (target.ColumnCount() != global_state.output_to_scan_converted_idx.size()) {
    throw InternalException("Lance scan output column count does not match mapping");
  }
  DropStaleVectorTypes(target);
  target.SetChildCardinality(output_size);
  for (idx_t i = 0; i < target.ColumnCount(); i++) {
    if (global_state.output_is_empty[i]) {
      target.data[i].Reference(Value::BOOLEAN(true), count_t(output_size));
      continue;
    }
    auto scan_idx = global_state.output_to_scan_converted_idx[i];
    if (scan_idx == DConstants::INVALID_INDEX) {
      if (global_state.deferred_materialization && i < global_state.output_to_deferred_idx.size() &&
          global_state.output_to_deferred_idx[i] != DConstants::INVALID_INDEX) {
        target.data[i].SetVectorType(VectorType::CONSTANT_VECTOR);
        ConstantVector::SetNull(target.data[i], true);
        continue;
      }
      throw InternalException("Lance scan output references invalid column");
    }
    if (scan_idx >= local_state.scan_converted.ColumnCount()) {
      throw InternalException("Lance scan output references invalid column");
    }
    if (global_state.output_is_duckdb_rowid[i]) {
      CastRowIdToDuckDBRowType(local_state.scan_converted.data[scan_idx], target.data[i],
                               output_size);
      continue;
    }
    target.data[i].Reference(local_state.scan_converted.data[scan_idx]);
  }
}

void LanceScanEmitBatch(ClientContext& context, const LanceScanBindData& bind_data,
                        LanceScanGlobalState& global_state, LanceScanLocalState& local_state,
                        idx_t output_size, DataChunk& output) {
  const auto& arrow_columns = bind_data.scan_arrow_table.GetColumns();
  local_state.scan_converted.Reset();
  DropStaleVectorTypes(local_state.scan_converted);
  local_state.scan_converted.SetChildCardinality(output_size);
  ArrowTableFunction::ArrowToDuckDB(local_state, arrow_columns, local_state.scan_converted);
  if (global_state.collect_metrics) {
    global_state.bytes_decoded.fetch_add(local_state.scan_converted.GetDataSize());
  }

  if (global_state.CanRemoveFilterColumns()) {
    local_state.all_columns.Reset();
    DropStaleVectorTypes(local_state.all_columns);
    local_state.all_columns.SetChildCardinality(output_size);
    FillLanceScanOutputFromConverted(global_state, local_state, output_size,
                                     local_state.all_columns);
    local_state.chunk_offset += output_size;
    if ((local_state.filters != nullptr) && !local_state.filter_pushed_down) {
      ApplyDuckDBFilters(context, *local_state.filters, local_state.all_columns,
                         local_state.filter_sel);
    }
    if (global_state.deferred_materialization && local_state.all_columns.size() > 0) {
      LanceFillDeferredColumns(context, bind_data, global_state, local_state,
                               local_state.all_columns, output_size);
    }
    output.ReferenceColumns(local_state.all_columns, global_state.projection_ids);
    return;
  }

  FillLanceScanOutputFromConverted(global_state, local_state, output_size, output);
  local_state.chunk_offset += output_size;
  if ((local_state.filters != nullptr) && !local_state.filter_pushed_down) {
    ApplyDuckDBFilters(context, *local_state.filters, output, local_state.filter_sel);
  }
  if (global_state.deferred_materialization && output.size() > 0) {
    LanceFillDeferredColumns(context, bind_data, global_state, local_state, output, output_size);
  }
}

bool LanceAdvancePartitionLeaf(const LanceScanBindData& bind_data,
                               LanceScanLocalState& local_state) {
  if (bind_data.partition_leaves.empty() ||
      local_state.partition_leaf_idx + 1 >= bind_data.partition_leaves.size()) {
    return false;
  }
  local_state.partition_leaf_idx++;
  local_state.chunk_offset = 0;
  local_state.chunk.reset();
  return true;
}

bool LanceAdvanceExhaustedBatch(const LanceScanBindData& bind_data,
                                LanceScanGlobalState& global_state,
                                LanceScanLocalState& local_state) {
  if (global_state.use_dataset_scanner) {
    return LanceAdvancePartitionLeaf(bind_data, local_state);
  }
  local_state.fragment_pos = global_state.next_fragment_idx.fetch_add(1);
  return true;
}

void LanceScanFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  if (!data.local_state) {
    return;
  }

  const auto& bind_data = data.bind_data->Cast<LanceScanBindData>();
  auto& global_state = data.global_state->Cast<LanceScanGlobalState>();
  auto& local_state = data.local_state->Cast<LanceScanLocalState>();

  if (global_state.count_only) {
    auto start = global_state.count_only_offset.fetch_add(STANDARD_VECTOR_SIZE);
    if (start >= global_state.count_only_total_rows) {
      LanceMarkLocalFinished(global_state, local_state);
      return;
    }
    auto output_size =
        MinValue<idx_t>(STANDARD_VECTOR_SIZE, global_state.count_only_total_rows - start);
    output.SetChildCardinality(output_size);
    output.Verify();
    return;
  }

  while (true) {
    if (local_state.stream == nullptr) {
      if (!LanceScanOpenStream(context, bind_data, global_state, local_state)) {
        LanceMarkLocalFinished(global_state, local_state);
        return;
      }
    }

    if (local_state.chunk_offset >= NumericCast<idx_t>(local_state.chunk->arrow_array.length)) {
      if (!LanceScanLoadNextBatch(local_state)) {
        if (!LanceAdvanceExhaustedBatch(bind_data, global_state, local_state)) {
          LanceMarkLocalFinished(global_state, local_state);
          return;
        }
        continue;
      }
    }

    auto remaining =
        NumericCast<idx_t>(local_state.chunk->arrow_array.length) - local_state.chunk_offset;
    auto output_size = MinValue<idx_t>(STANDARD_VECTOR_SIZE, remaining);
    global_state.lines_read.fetch_add(output_size);

    LanceScanEmitBatch(context, bind_data, global_state, local_state, output_size, output);

    if (output.size() == 0) {
      continue;
    }
    output.Verify();
    return;
  }
}

InsertionOrderPreservingMap<string> LanceScanToString(TableFunctionToStringInput& input) {
  InsertionOrderPreservingMap<string> result;
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();

  result["Lance Path"] = bind_data.file_path;
  if (!bind_data.partition_column.empty()) {
    result["Lance Partition Column"] = bind_data.partition_column;
    result["Lance Partition Pruning"] = bind_data.partition_full_scan ? "full-scan" : "predicate";
    result["Lance Partition Selected"] = to_string(bind_data.partition_selected_count);
    result["Lance Partition Pruned"] = to_string(bind_data.partition_pruned_count);
  }
  result["Lance Explain Verbose"] = ::hyleon::common::text::BoolText(bind_data.explain_verbose);
  result["Lance Pushed Filter Parts"] = to_string(bind_data.lance_pushed_filter_ir_parts.size());
  if (!bind_data.pushdown_verdicts.empty()) {
    result["Lance Pushdown Verdicts"] = StringUtil::Join(bind_data.pushdown_verdicts, ",");
  }
  result["Lance Dataset Cache Hit"] = ::hyleon::common::text::BoolText(bind_data.dataset_cache_hit);
  result["Lance Sampling Pushdown"] =
      ::hyleon::common::text::BoolText(bind_data.sampling_pushed_down);
  if (bind_data.sampling_pushed_down) {
    result["Lance Sample Percentage"] = to_string(bind_data.sample_percentage);
    result["Lance Sample Seed"] = to_string(bind_data.sample_seed);
    result["Lance Sample Repeatable"] =
        ::hyleon::common::text::BoolText(bind_data.sample_repeatable);
  }
  result["Lance Limit Offset Pushdown"] =
      ::hyleon::common::text::BoolText(bind_data.limit_offset_pushed_down);
  result["Lance Limit"] =
      bind_data.pushed_limit.IsValid() ? to_string(bind_data.pushed_limit.GetIndex()) : "none";
  result["Lance Offset"] = to_string(bind_data.pushed_offset);

  string filter_ir_msg;
  if (!bind_data.lance_pushed_filter_ir_parts.empty()) {
    TryEncodeLanceFilterIRMessage(bind_data.lance_pushed_filter_ir_parts, filter_ir_msg);
  }

  result["Lance Filter IR Bytes (Bind)"] = to_string(filter_ir_msg.size());

  LanceScanExplainOutput explain;
  if (bind_data.mem_wal_enabled) {
    result["Lance MemWAL"] = "true";
  } else if (TryLanceExplainDatasetScan(bind_data.dataset, nullptr,
                                        filter_ir_msg.empty() ? nullptr : &filter_ir_msg,
                                        bind_data.pushed_limit, bind_data.pushed_offset,
                                        bind_data.explain_verbose, explain)) {
    result["Lance Plan (Bind)"] = explain.plan;
  } else if (!explain.error.empty()) {
    result["Lance Plan Error (Bind)"] = explain.error;
  }

  return result;
}

void AddLanceScanExplainInfo(TableFunctionGetMetricsInput& input,
                             const LanceScanBindData& bind_data,
                             LanceScanGlobalState& global_state) {
  auto& metrics = input.operator_metrics;
  if (!bind_data.mem_wal_enabled && !global_state.explain_computed.load()) {
    std::lock_guard<std::mutex> const guard(global_state.explain_mutex);
    if (!global_state.explain_computed.load()) {
      LanceScanExplainOutput explain;
      auto ok = TryLanceExplainDatasetScan(
          bind_data.dataset, &global_state.scan_column_names,
          global_state.lance_filter_ir.empty() ? nullptr : &global_state.lance_filter_ir,
          global_state.pushed_limit, global_state.pushed_offset, bind_data.explain_verbose,
          explain);
      if (ok) {
        global_state.explain_plan = std::move(explain.plan);
      } else {
        global_state.explain_error = std::move(explain.error);
      }
      global_state.explain_computed.store(true);
    }
  }
  if (!global_state.explain_plan.empty()) {
    metrics.AddExtraInfo("Lance Plan", global_state.explain_plan);
  } else if (!global_state.explain_error.empty()) {
    metrics.AddExtraInfo("Lance Plan Error", global_state.explain_error);
  }
}

void LanceScanGetMetrics(TableFunctionGetMetricsInput& input) {
  if (!input.global_state) {
    return;
  }
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();
  auto& global_state = input.global_state->Cast<LanceScanGlobalState>();
  auto& metrics = input.operator_metrics;

  metrics.rows_scanned = global_state.lines_read.load();
  metrics.AddExtraInfo("Lance Path", bind_data.file_path);
  metrics.AddExtraInfo("Lance Explain Verbose",
                       std::string(::hyleon::common::text::BoolText(bind_data.explain_verbose)));
  metrics.AddExtraInfo("Lance Dataset Cache Hit",
                       std::string(::hyleon::common::text::BoolText(bind_data.dataset_cache_hit)));
  metrics.AddExtraInfo("Lance Scan Mode",
                       global_state.use_dataset_scanner ? "dataset" : "fragment");
  if (bind_data.mem_wal_enabled) {
    metrics.AddExtraInfo("Lance MemWAL", "true");
  }
  const auto finished_at_ns = global_state.finished_at_ns.load(std::memory_order_relaxed);
  const auto scan_end =
      finished_at_ns > 0
          ? std::chrono::steady_clock::time_point(std::chrono::nanoseconds(finished_at_ns))
          : std::chrono::steady_clock::now();
  const auto scan_wall_seconds =
      std::chrono::duration<double>(scan_end - global_state.started_at).count();
  metrics.AddExtraInfo("Lance Scan Wall", StringUtil::Format("%.2fms", scan_wall_seconds * 1000.0));
  metrics.AddExtraInfo("Lance Scan Parallelism", to_string(global_state.max_threads));
  metrics.AddExtraInfo("Lance Fragment Readahead", to_string(global_state.fragment_readahead));
  metrics.AddExtraInfo(
      "Lance Deferred Materialization",
      std::string(::hyleon::common::text::BoolText(global_state.deferred_materialization)));
  if (global_state.deferred_materialization) {
    metrics.AddExtraInfo("Lance Deferred Columns",
                         StringUtil::Join(global_state.deferred_column_names, ", "));
  }
  metrics.AddExtraInfo(
      "Lance Sampling Pushdown",
      std::string(::hyleon::common::text::BoolText(global_state.sampling_pushed_down)));
  if (global_state.sampling_pushed_down) {
    metrics.AddExtraInfo("Lance Sample Percentage", to_string(global_state.sample_percentage));
    metrics.AddExtraInfo("Lance Sample Seed", to_string(global_state.sample_seed));
    metrics.AddExtraInfo(
        "Lance Sample Repeatable",
        std::string(::hyleon::common::text::BoolText(global_state.sample_repeatable)));
  }
  metrics.AddExtraInfo(
      "Lance Limit Offset Pushdown",
      std::string(::hyleon::common::text::BoolText(global_state.limit_offset_pushed_down)));
  metrics.AddExtraInfo("Lance Limit", global_state.pushed_limit.IsValid()
                                          ? to_string(global_state.pushed_limit.GetIndex())
                                          : "none");
  metrics.AddExtraInfo("Lance Offset", to_string(global_state.pushed_offset));
  metrics.AddExtraInfo("Lance Fragments", to_string(global_state.fragment_ids.size()));
  metrics.AddExtraInfo("Lance Max Threads", to_string(global_state.max_threads));
  metrics.AddExtraInfo("Lance Streams Opened", to_string(global_state.streams_opened.load()));
  metrics.AddExtraInfo("Lance Filter Pushdown Fallbacks",
                       to_string(global_state.filter_pushdown_fallbacks.load()));
  metrics.AddExtraInfo("Lance Record Batches", to_string(global_state.record_batches.load()));
  metrics.AddExtraInfo("Lance Record Batch Rows", to_string(global_state.record_batch_rows.load()));
  metrics.AddExtraInfo("Lance Rows Scanned", to_string(global_state.lines_read.load()));
  if (global_state.collect_metrics) {
    metrics.AddExtraInfo("Lance Bytes Decoded", to_string(global_state.bytes_decoded.load()));
  }
  if (!global_state.pushed_predicates.empty()) {
    metrics.AddExtraInfo("Lance Filter Pushed",
                         StringUtil::Join(global_state.pushed_predicates, "\n"));
  }
  if (!global_state.rejected_predicates.empty()) {
    metrics.AddExtraInfo("Lance Filter Not Pushed",
                         StringUtil::Join(global_state.rejected_predicates, "\n"));
  }

  if (global_state.count_only) {
    metrics.AddExtraInfo("Lance Count Only", "true");
    metrics.AddExtraInfo("Lance Count Total Rows", to_string(global_state.count_only_total_rows));
    return;
  }

  metrics.AddExtraInfo("Lance Filter IR Bytes", to_string(global_state.lance_filter_ir.size()));
  if (!global_state.scan_column_names.empty()) {
    metrics.AddExtraInfo("Lance Projection",
                         StringUtil::Join(global_state.scan_column_names, "\n"));
  }

  AddLanceScanExplainInfo(input, bind_data, global_state);
}

}  // namespace duckdb::hyleon::operators::lance
