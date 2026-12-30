#include <cstdint>
#include "duckdb.hpp"

#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"
#include "hyleon/common/text/bool_text.hpp"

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
#include <cstring>
#include <mutex>
#include <string>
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

struct LanceExecGlobalState : public ArrowScanGlobalState {
  std::atomic<idx_t> lines_read{0};
  std::atomic<idx_t> record_batches{0};
  std::atomic<idx_t> record_batch_rows{0};
  std::atomic<idx_t> bytes_decoded{0};
  std::atomic<idx_t> filter_pushdown_fallbacks{0};

  bool collect_metrics = false;
  vector<string> pushed_predicates;
  std::mutex stream_open_mutex;
  bool filter_pushed_down = false;
  string first_stream_failure;
};

struct LanceExecLocalState : public LanceStreamLocalState {
  explicit LanceExecLocalState(unique_ptr<ArrowArrayWrapper> current_chunk, ClientContext& context)
      : LanceStreamLocalState(std::move(current_chunk), context) {}

  LanceExecGlobalState* global_state = nullptr;
};

struct LanceExecStreamMetrics {
  LanceExecGlobalState* global;

  void RowsScanned(idx_t rows) const {
    global->lines_read.fetch_add(rows);
  }
  void OutputConverted(DataChunk& output) const {
    if (global->collect_metrics) {
      global->bytes_decoded.fetch_add(output.GetDataSize());
    }
  }
};

void* LanceOpenExecStreamRaw(const LanceExecBindData& bind_data, bool with_filter,
                             int64_t threads) {
  const auto& exec_ir = with_filter ? bind_data.exec_ir : bind_data.exec_ir_without_filter;
  return lance_create_dataset_exec_stream_ir(bind_data.dataset, const_data_ptr_cast(exec_ir.data()),
                                             exec_ir.size(), threads);
}

unique_ptr<FunctionData> LanceExecBind(ClientContext& context, TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  if (input.inputs.size() != 2 ||
      duckdb::hyleon::extension::Argument(input, 0, "LanceExecBind").IsNull() ||
      duckdb::hyleon::extension::Argument(input, 1, "LanceExecBind").IsNull()) {
    throw InvalidInputException("__lance_exec requires (path, exec_ir)");
  }

  auto result = make_uniq<LanceExecBindData>();
  result->file_path = duckdb::hyleon::extension::ArgumentString(input, 0, "LanceExecBind");
  result->exec_ir = duckdb::hyleon::extension::Argument(input, 1, "LanceExecBind")
                        .DefaultCastAs(LogicalType::BLOB)
                        .GetValue<string>();

  result->dataset_entry =
      LanceGetOrOpenDatasetEntry(context, result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
  LanceRequireDataset(result->dataset, result->file_path);

  auto* schema_handle = lance_get_exec_schema(
      result->dataset,
      result->exec_ir.empty() ? nullptr : const_data_ptr_cast(result->exec_ir.data()),
      result->exec_ir.size());
  LanceLoadArrowSchema(
      context, schema_handle, "Lance exec IR", result->file_path,
      {&result->schema_root.arrow_schema, &result->arrow_table, &result->names, &result->types},
      return_types, names);
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceExecInitGlobal(ClientContext& context,
                                                         TableFunctionInitInput& input) {
  auto state = make_uniq_base<GlobalTableFunctionState, LanceExecGlobalState>();
  auto& global = state->Cast<LanceExecGlobalState>();
  global.collect_metrics = QueryProfiler::Get(context).IsEnabled();
  if (input.bind_data) {
    const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
    LanceAuthorizeTableId(context, bind_data.authorization_table_id, "SELECT", "SELECT");
    global.pushed_predicates = bind_data.pushed_predicates;
    global.filter_pushed_down = bind_data.filter_pushed_down;
  }
  return state;
}

unique_ptr<LocalTableFunctionState> LanceExecLocalInit(ExecutionContext& context,
                                                       TableFunctionInitInput& input,
                                                       GlobalTableFunctionState* global_state) {
  const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
  auto& global = global_state->Cast<LanceExecGlobalState>();

  auto chunk = make_uniq<ArrowArrayWrapper>();
  auto result = make_uniq<LanceExecLocalState>(std::move(chunk), context.client);
  result->global_state = &global;
  result->filter_pushed_down = global.filter_pushed_down;
  std::lock_guard<std::mutex> const lock(global.stream_open_mutex);
  if (!global.first_stream_failure.empty()) {
    ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
  }
  auto threads = NumericCast<int64_t>(context.client.db->NumberOfThreads());
  if (global.filter_pushed_down && !bind_data.exec_ir_without_filter.empty()) {
    auto attempt = LanceCreateStreamChecked(LanceOpenExecStreamRaw(bind_data, true, threads));
    if (attempt.IsSuccess()) {
      result->stream = attempt.stream;
      return result;
    }
    const auto decision = LanceDecideFilterFallback(attempt.failure, false, false);
    if (decision.retry) {
      global.filter_pushdown_fallbacks.fetch_add(1);
      global.filter_pushed_down = false;
      result->filter_pushed_down = false;
      auto retry = LanceCreateStreamChecked(LanceOpenExecStreamRaw(bind_data, false, threads));
      if (retry.IsSuccess()) {
        result->stream = retry.stream;
        return result;
      }
      global.first_stream_failure = LanceDescribeStreamCreateFailure(
          LanceCombineStreamCreateFailures(attempt.failure, retry.failure));
      ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
    }
    global.first_stream_failure = LanceDescribeStreamCreateFailure(attempt.failure);
    ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
  }
  const auto uses_fallback_ir = !bind_data.exec_ir_without_filter.empty();
  auto opened =
      LanceCreateStreamChecked(LanceOpenExecStreamRaw(bind_data, !uses_fallback_ir, threads));
  if (opened.IsFailure()) {
    global.first_stream_failure = LanceDescribeStreamCreateFailure(opened.failure);
    ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
  }
  result->stream = opened.stream;
  return result;
}

bool LanceExecLoadNextBatch(LanceExecLocalState& local_state) {
  if (local_state.stream == nullptr) {
    return false;
  }
  OwnedArrowBatch batch;
  try {
    if (!LanceNextStreamBatchToArrowChunk(local_state.stream, batch)) {
      return false;
    }
  } catch (const IOException& error) {
    if (local_state.global_state == nullptr ||
        local_state.global_state->pushed_predicates.empty()) {
      throw;
    }
    ThrowLancePushedPredicateFailure(local_state.global_state->pushed_predicates, error);
  }

  batch.CoerceLanceColumns();
  auto& new_chunk = batch.chunk;

  if (local_state.global_state != nullptr) {
    local_state.global_state->record_batches.fetch_add(1);
    auto rows = NumericCast<idx_t>(new_chunk->arrow_array.length);
    local_state.global_state->record_batch_rows.fetch_add(rows);
  }

  local_state.chunk = std::move(batch.chunk);
  local_state.Reset();
  return true;
}

void LanceExecFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  if (!data.local_state) {
    return;
  }

  const auto& bind_data = data.bind_data->Cast<LanceExecBindData>();
  auto& global_state = data.global_state->Cast<LanceExecGlobalState>();
  auto& local_state = data.local_state->Cast<LanceExecLocalState>();

  LanceStreamScanOutput(
      context, output, local_state, global_state, bind_data.arrow_table,
      [&]() { return LanceExecLoadNextBatch(local_state); }, LanceExecStreamMetrics{&global_state});
}

InsertionOrderPreservingMap<string> LanceExecToString(TableFunctionToStringInput& input) {
  InsertionOrderPreservingMap<string> result;
  const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
  result["Lance Path"] = bind_data.file_path;
  result["Lance Exec IR Bytes"] = to_string(bind_data.exec_ir.size());
  result["Lance Dataset Cache Hit"] = ::hyleon::common::text::BoolText(bind_data.dataset_cache_hit);
  return result;
}

void LanceExecGetMetrics(TableFunctionGetMetricsInput& input) {
  if (!input.global_state) {
    return;
  }
  const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
  auto& global_state = input.global_state->Cast<LanceExecGlobalState>();
  auto& metrics = input.operator_metrics;

  metrics.rows_scanned = global_state.lines_read.load();
  metrics.AddExtraInfo("Lance Path", bind_data.file_path);
  metrics.AddExtraInfo("Lance Exec IR Bytes", to_string(bind_data.exec_ir.size()));
  metrics.AddExtraInfo("Lance Filter Pushdown Fallbacks",
                       to_string(global_state.filter_pushdown_fallbacks.load()));
  metrics.AddExtraInfo("Lance Dataset Cache Hit",
                       std::string(::hyleon::common::text::BoolText(bind_data.dataset_cache_hit)));
  metrics.AddExtraInfo("Lance Record Batches", to_string(global_state.record_batches.load()));
  metrics.AddExtraInfo("Lance Record Batch Rows", to_string(global_state.record_batch_rows.load()));
  metrics.AddExtraInfo("Lance Rows Scanned", to_string(global_state.lines_read.load()));
  if (global_state.collect_metrics) {
    metrics.AddExtraInfo("Lance Bytes Decoded", to_string(global_state.bytes_decoded.load()));
  }
}

TableFunction LanceExecFunction() {
  TableFunction function("__lance_exec", {LogicalType::VARCHAR, LogicalType::BLOB}, LanceExecFunc,
                         LanceExecBind, LanceExecInitGlobal, LanceExecLocalInit);
  function.to_string = LanceExecToString;
  function.get_metrics = LanceExecGetMetrics;
  return function;
}

}  // namespace duckdb::hyleon::operators::lance
