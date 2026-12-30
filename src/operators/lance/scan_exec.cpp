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

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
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

namespace duckdb::hyleon::operators::lance {

void LanceMarkScanFinished(LanceScanGlobalState& scan_state) {
  if (!scan_state.collect_metrics) {
    return;
  }
  const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  scan_state.finished_at_ns.store(now_ns, std::memory_order_relaxed);
}

void LanceMarkLocalFinished(LanceScanGlobalState& scan_state, LanceScanLocalState& local_state) {
  if (local_state.eof_marked) {
    return;
  }
  local_state.eof_marked = true;
  if (scan_state.active_local_states.fetch_sub(1) == 1) {
    LanceMarkScanFinished(scan_state);
  }
}

unique_ptr<LocalTableFunctionState> LanceScanLocalInit(ExecutionContext& context,
                                                       TableFunctionInitInput& input,
                                                       GlobalTableFunctionState* global_state) {
  auto& scan_global = global_state->Cast<LanceScanGlobalState>();
  auto chunk = make_uniq<ArrowArrayWrapper>();
  auto result = make_uniq<LanceScanLocalState>(std::move(chunk), context.client);
  result->column_ids = scan_global.scan_column_ids;
  result->filters = input.filters.get();
  result->global_state = &scan_global;
  result->filter_pushed_down = scan_global.filter_pushed_down;
  if (scan_global.CanRemoveFilterColumns()) {
    result->all_columns.Initialize(context.client, scan_global.scanned_types);
  }
  result->scan_converted.Initialize(context.client, scan_global.scan_converted_types);
  if (scan_global.deferred_materialization) {
    result->deferred_converted.Initialize(context.client, scan_global.deferred_column_types);
  }
  if (scan_global.count_only) {
    scan_global.active_local_states.fetch_add(1);
    return result;
  }
  if (scan_global.use_dataset_scanner) {
    scan_global.active_local_states.fetch_add(1);
    return result;
  }
  auto fragment_pos = scan_global.next_fragment_idx.fetch_add(1);
  if (fragment_pos >= scan_global.fragment_ids.size()) {
    return nullptr;
  }
  scan_global.active_local_states.fetch_add(1);
  result->fragment_pos = fragment_pos;
  return result;
}

void* LanceOpenDatasetStreamRaw(void* dataset, vector<const char*>& columns,
                                const uint8_t* filter_ir, idx_t filter_ir_len,
                                const LanceDatasetScanOptions& options, bool with_filter) {
  return lance_create_dataset_stream_ir(dataset, columns.data(), columns.size(),
                                        with_filter ? filter_ir : nullptr,
                                        with_filter ? filter_ir_len : 0, &options);
}

void* LanceOpenFragmentStreamRaw(void* dataset, uint64_t fragment_id, vector<const char*>& columns,
                                 const uint8_t* filter_ir, idx_t filter_ir_len,
                                 const LanceScanReadahead& readahead, bool with_filter) {
  return lance_create_fragment_stream_ir(dataset, fragment_id, columns.data(), columns.size(),
                                         with_filter ? filter_ir : nullptr,
                                         with_filter ? filter_ir_len : 0, &readahead);
}

template <class OPEN>
LanceStreamCreateResult LanceRetryWithoutFilter(const OPEN& open_with_filter,
                                                bool limit_offset_pushed_down,
                                                std::atomic<idx_t>& filter_pushdown_fallbacks,
                                                bool& filter_pushed_down) {
  auto first = open_with_filter(true);
  if (first.IsSuccess()) {
    return first;
  }
  const auto decision =
      LanceDecideFilterFallback(first.failure, limit_offset_pushed_down, filter_pushed_down);
  if (!decision.retry) {
    return first;
  }
  if (decision.count_fallback) {
    filter_pushdown_fallbacks.fetch_add(1);
  }
  filter_pushed_down = false;
  auto retry = open_with_filter(false);
  if (retry.IsSuccess()) {
    return retry;
  }
  return LanceStreamCreateOutcomeOfRawHandle(
      nullptr, LanceCombineStreamCreateFailures(first.failure, retry.failure));
}

LanceStreamCreateResult LanceCreateDatasetStream(void* dataset, vector<const char*>& columns,
                                                 const uint8_t* filter_ir, idx_t filter_ir_len,
                                                 const LanceDatasetScanOptions& options,
                                                 LanceScanGlobalState& global_state,
                                                 bool& filter_pushed_down) {
  auto open_stream = [&](bool with_filter) {
    return LanceCreateStreamChecked(LanceOpenDatasetStreamRaw(dataset, columns, filter_ir,
                                                              filter_ir_len, options, with_filter));
  };
  if (filter_ir == nullptr) {
    return open_stream(false);
  }
  return LanceRetryWithoutFilter(open_stream, global_state.limit_offset_pushed_down,
                                 global_state.filter_pushdown_fallbacks, filter_pushed_down);
}

struct LanceFragmentStreamRequest {
  void* dataset = nullptr;
  uint64_t fragment_id = 0;
  vector<const char*>* columns = nullptr;
  const uint8_t* filter_ir = nullptr;
  idx_t filter_ir_len = 0;
};

LanceScanReadahead LanceResolveReadahead(ClientContext& context) {
  return {LanceReadaheadSetting(context, kLanceOptionFragmentReadahead),
          LanceReadaheadSetting(context, kLanceOptionBatchReadahead)};
}

LanceStreamCreateResult LanceCreateFragmentStream(ClientContext& context,
                                                  const LanceFragmentStreamRequest& request,
                                                  LanceScanGlobalState& global_state,
                                                  bool& filter_pushed_down) {
  const auto readahead = LanceResolveReadahead(context);
  auto open_stream = [&](bool with_filter) {
    return LanceCreateStreamChecked(LanceOpenFragmentStreamRaw(
        request.dataset, request.fragment_id, *request.columns, request.filter_ir,
        request.filter_ir_len, readahead, with_filter));
  };
  if (request.filter_ir == nullptr) {
    return open_stream(false);
  }
  return LanceRetryWithoutFilter(open_stream, global_state.limit_offset_pushed_down,
                                 global_state.filter_pushdown_fallbacks, filter_pushed_down);
}

bool LanceScanOpenStream(ClientContext& context, const LanceScanBindData& bind_data,
                         LanceScanGlobalState& global_state, LanceScanLocalState& local_state) {
  if (local_state.stream != nullptr) {
    lance_close_stream(local_state.stream);
    local_state.stream = nullptr;
  }

  auto readahead = LanceResolveReadahead(context);
  if (global_state.small_fragment_scanner) {
    readahead.fragment = global_state.fragment_readahead;
  }

  void* active_dataset = bind_data.dataset;
  if (!bind_data.partition_leaves.empty()) {
    if (local_state.partition_leaf_idx >= bind_data.partition_leaves.size()) {
      return false;
    }
    active_dataset = bind_data.partition_leaves[local_state.partition_leaf_idx].dataset;
  }

  vector<const char*> columns = LanceStringPointerArray(global_state.scan_column_names);

  const uint8_t* const filter_ir = global_state.lance_filter_ir.empty()
                                       ? nullptr
                                       : const_data_ptr_cast(global_state.lance_filter_ir.data());
  auto filter_ir_len = global_state.lance_filter_ir.size();
  local_state.filter_pushed_down =
      global_state.filter_pushed_down && (filter_ir != nullptr) && filter_ir_len > 0;

  void* stream = nullptr;
  LanceStreamCreateFailure create_failure;
  const bool use_dataset_scan = bind_data.mem_wal_enabled || global_state.use_dataset_scanner;
  if (!bind_data.mem_wal_enabled && global_state.sampling_pushed_down) {
    local_state.filter_pushed_down = false;
    stream = lance_create_dataset_sample_stream_ir(
        active_dataset, columns.data(), columns.size(), global_state.sample_percentage,
        global_state.sample_seed, global_state.sample_repeatable ? 1 : 0);
  } else if (!bind_data.mem_wal_enabled && global_state.use_dataset_take) {
    auto* row_ids_ptr =
        global_state.take_row_ids.empty() ? nullptr : global_state.take_row_ids.data();
    stream = lance_create_dataset_take_stream(active_dataset, row_ids_ptr,
                                              global_state.take_row_ids.size(), columns.data(),
                                              columns.size(), true);
  } else if (use_dataset_scan) {
    auto limit_i64 = global_state.pushed_limit.IsValid()
                         ? NumericCast<int64_t>(global_state.pushed_limit.GetIndex())
                         : static_cast<int64_t>(-1);
    auto offset_i64 = NumericCast<int64_t>(global_state.pushed_offset);
    const LanceDatasetScanOptions options{limit_i64, offset_i64, readahead};
    const auto created =
        LanceCreateDatasetStream(active_dataset, columns, filter_ir, filter_ir_len, options,
                                 global_state, local_state.filter_pushed_down);
    stream = created.stream;
    create_failure = created.failure;
  } else {
    if (local_state.fragment_pos >= global_state.fragment_ids.size()) {
      return false;
    }
    auto fragment_id = global_state.fragment_ids[local_state.fragment_pos];

    const LanceFragmentStreamRequest request{active_dataset, fragment_id, &columns, filter_ir,
                                             filter_ir_len};
    const auto created =
        LanceCreateFragmentStream(context, request, global_state, local_state.filter_pushed_down);
    stream = created.stream;
    create_failure = created.failure;
  }
  if (stream == nullptr) {
    throw IOException("Failed to create Lance scan stream: " +
                      LanceDescribeStreamCreateFailure(create_failure));
  }
  global_state.streams_opened.fetch_add(1);
  local_state.stream = stream;
  return true;
}

[[noreturn]] void ThrowLancePushedPredicateFailure(const vector<string>& predicates,
                                                   const IOException& error) {
  throw IOException(
      "Lance failed to apply the SQL predicate(s) \"%s\" pushed down from the WHERE clause. "
      "Rewrite the SQL predicate if the error below is about it. Underlying error: %s",
      StringUtil::Join(predicates, "; "), error.what());
}

bool LanceScanLoadNextBatch(LanceScanLocalState& local_state) {
  if (local_state.stream == nullptr) {
    return false;
  }

  OwnedArrowBatch batch;
  try {
    if (!LanceNextStreamBatchToArrowChunk(local_state.stream, batch)) {
      return false;
    }
  } catch (const IOException& error) {
    if (!local_state.filter_pushed_down || local_state.global_state == nullptr ||
        local_state.global_state->pushed_predicates.empty()) {
      throw;
    }
    ThrowLancePushedPredicateFailure(local_state.global_state->pushed_predicates, error);
  }

  batch.CoerceLanceColumns();
  auto& new_chunk = batch.chunk;
  auto& tmp_schema = batch.schema.arrow_schema;

  if ((local_state.global_state != nullptr) && tmp_schema.n_children > 0 &&
      new_chunk->arrow_array.n_children == tmp_schema.n_children &&
      !local_state.global_state->scan_column_names.empty()) {
    unordered_map<string, idx_t> idx_by_name;
    auto const child_count = NumericCast<idx_t>(tmp_schema.n_children);
    const std::span<ArrowSchema*> schema_children(tmp_schema.children,
                                                  static_cast<size_t>(child_count));
    const std::span<ArrowArray*> array_children(new_chunk->arrow_array.children,
                                                static_cast<size_t>(child_count));
    idx_by_name.reserve(child_count);
    for (idx_t i = 0; i < child_count; i++) {
      auto* child_schema = schema_children[i];
      if ((child_schema == nullptr) || (child_schema->name == nullptr)) {
        continue;
      }
      idx_by_name.emplace(child_schema->name, i);
    }

    auto expected_count = NumericCast<idx_t>(local_state.global_state->scan_column_names.size());
    vector<ArrowArray*> old_children;
    old_children.reserve(child_count);
    for (idx_t i = 0; i < child_count; i++) {
      old_children.push_back(array_children[i]);
    }

    for (idx_t i = 0; i < expected_count; i++) {
      auto& expected = local_state.global_state->scan_column_names[i];
      auto it = idx_by_name.find(expected);
      if (it == idx_by_name.end()) {
        throw IOException("Missing expected column in Arrow batch: " + expected);
      }
      array_children[i] = old_children[it->second];
    }
  }

  if (local_state.global_state != nullptr) {
    local_state.global_state->record_batches.fetch_add(1);
    auto rows = NumericCast<idx_t>(new_chunk->arrow_array.length);
    local_state.global_state->record_batch_rows.fetch_add(rows);
  }

  local_state.chunk = std::move(batch.chunk);
  local_state.Reset();
  return true;
}

void DropStaleVectorTypes(DataChunk& chunk) {
  for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
    auto& vector = chunk.data[column];
    if (vector.GetVectorType() != VectorType::FLAT_VECTOR) {
      vector.Flatten();
    }
  }
}

}  // namespace duckdb::hyleon::operators::lance
