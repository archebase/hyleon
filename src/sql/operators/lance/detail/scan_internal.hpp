#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/insertion_order_preserving_map.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "hyleon/sql/operators/scan_bind_data.hpp"
#include "hyleon/storage/lance_common.hpp"

namespace hyleon::sql {

using namespace ::duckdb;

inline constexpr column_t kLanceColumnIdentifierRowId = uint64_t{9223372036854775900ULL};

inline constexpr const char* kLanceRowidPointLookupError =
    "Lance point lookup requires non-negative integer rowid/_rowid values";

struct LanceScanGlobalState : public GlobalTableFunctionState {
  std::atomic<idx_t> next_fragment_idx{0};
  std::atomic<idx_t> lines_read{0};
  std::atomic<idx_t> record_batches{0};
  std::atomic<idx_t> record_batch_rows{0};
  std::atomic<idx_t> streams_opened{0};
  std::atomic<idx_t> filter_pushdown_fallbacks{0};
  std::atomic<idx_t> bytes_decoded{0};

  bool collect_metrics = false;
  vector<string> pushed_predicates;
  vector<string> rejected_predicates;

  bool use_dataset_scanner = false;
  bool sampling_pushed_down = false;
  double sample_percentage = 0.0;
  int64_t sample_seed = -1;
  bool sample_repeatable = false;
  bool use_dataset_take = false;
  bool limit_offset_pushed_down = false;
  optional_idx pushed_limit = optional_idx::Invalid();
  idx_t pushed_offset = 0;

  vector<uint64_t> take_row_ids;
  vector<uint64_t> fragment_ids;
  idx_t max_threads = 1;
  bool small_fragment_scanner = false;
  int64_t fragment_readahead = 2;
  std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();
  std::atomic<int64_t> finished_at_ns{0};
  std::atomic<idx_t> active_local_states{0};

  vector<idx_t> projection_ids;
  vector<LogicalType> scanned_types;

  vector<LogicalType> scan_converted_types;

  vector<idx_t> output_to_scan_converted_idx;
  vector<bool> output_is_duckdb_rowid;
  vector<bool> output_is_empty;

  vector<column_t> scan_column_ids;
  vector<string> scan_column_names;
  string lance_filter_ir;
  bool filter_pushed_down = false;

  bool count_only = false;
  idx_t count_only_total_rows = 0;
  std::atomic<idx_t> count_only_offset{0};

  bool deferred_materialization = false;
  vector<string> deferred_column_names;
  vector<LogicalType> deferred_column_types;
  vector<idx_t> output_to_deferred_idx;
  idx_t rowid_scan_converted_idx = DConstants::INVALID_INDEX;

  std::atomic<bool> explain_computed{false};
  string explain_plan;
  string explain_error;
  std::mutex explain_mutex;

  [[nodiscard]] idx_t MaxThreads() const override {
    return max_threads;
  }
  [[nodiscard]] bool CanRemoveFilterColumns() const {
    return !projection_ids.empty();
  }
  void UseDatasetScanner() {
    use_dataset_scanner = true;
    max_threads = 1;
  }
  void UseTakeRowIdsScan(vector<uint64_t> row_ids) {
    lance_filter_ir.clear();
    filter_pushed_down = false;
    pushed_predicates.clear();
    rejected_predicates.clear();
    UseDatasetScanner();
    use_dataset_take = true;
    take_row_ids = std::move(row_ids);
  }
};

struct LanceScanLocalState : public ArrowScanLocalState {
  explicit LanceScanLocalState(unique_ptr<ArrowArrayWrapper> current_chunk, ClientContext& context)
      : ArrowScanLocalState(std::move(current_chunk), context), filter_sel(STANDARD_VECTOR_SIZE) {}

  DataChunk scan_converted;
  DataChunk deferred_converted;
  shared_ptr<ArrowArrayWrapper> deferred_arrow_owner;
  void* stream = nullptr;
  LanceScanGlobalState* global_state = nullptr;
  idx_t fragment_pos = 0;
  idx_t partition_leaf_idx = 0;
  bool filter_pushed_down = false;
  bool eof_marked = false;
  SelectionVector filter_sel;

  ~LanceScanLocalState() override {
    if (stream != nullptr) {
      lance_close_stream(stream);
    }
  }
  LanceScanLocalState(const LanceScanLocalState&) = delete;
  LanceScanLocalState& operator=(const LanceScanLocalState&) = delete;
  LanceScanLocalState(LanceScanLocalState&&) = delete;
  LanceScanLocalState& operator=(LanceScanLocalState&&) = delete;
};

struct LanceExecBindData : public TableFunctionData {
  string file_path;
  string exec_ir;
  string exec_ir_without_filter;
  bool filter_pushed_down = false;
  int64_t authorization_table_id = 0;

  shared_ptr<LanceDatasetCacheEntry> dataset_entry;
  void* dataset = nullptr;
  bool dataset_cache_hit = false;
  ArrowSchemaWrapper schema_root;
  ArrowTableSchema arrow_table;
  vector<string> names;
  vector<LogicalType> types;
  vector<string> pushed_predicates;

  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }
};

struct LanceScanUnder {
  LogicalGet* get = nullptr;
  LanceScanBindData* bind = nullptr;
  vector<LogicalFilter*> filters;
  vector<const vector<unique_ptr<Expression>>*> projections;
};

bool TryBuildLanceColumnIndexPath(const vector<string>& names, const vector<LogicalType>& types,
                                  const ColumnIndex& col_index, string& out_path);
optional_idx LanceScanRowCount(const LanceScanBindData& bind_data);
unique_ptr<NodeStatistics> LanceScanCardinality(ClientContext& context,
                                                const FunctionData* bind_data_p);
bool LancePushdownExpression(ClientContext& context, const LogicalGet& get, Expression& expr);
vector<PartitionStatistics> LanceScanGetPartitionStats(ClientContext& context,
                                                       GetPartitionStatsInput& input);
bool IsLanceVirtualRowIdColumnId(column_t col_id);
bool IsLikelyHeavyColumnType(const LogicalType& type);
bool LanceDeferredMaterializationEnabled(ClientContext& context);
virtual_column_map_t LanceGetVirtualColumns(ClientContext& context,
                                            optional_ptr<FunctionData> data);
bool LanceSupportsPushdownType(const FunctionData& bind_data, idx_t col_idx);
bool TryParseRowIdValue(const Value& value, uint64_t& out);
bool TryExtractTakeRowIdsFromFilter(const TableFilter& filter, vector<uint64_t>& out_row_ids);
bool IsTakeRowIdFilter(const TableFilter& filter);
bool TryExtractTakeRowIdsFromFilters(const TableFilterSet& filters, const idx_t row_id_col_idx,
                                     vector<uint64_t>& out_row_ids);
void LancePushdownComplexFilter(ClientContext& context, LogicalGet& get, FunctionData* bind_data,
                                vector<unique_ptr<Expression>>& filters);
unique_ptr<FunctionData> LanceScanBind(ClientContext& context, TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names);
void LanceScanSerialize(Serializer& serializer, const optional_ptr<FunctionData> bind_data,
                        const BoundTableFunction& function);
unique_ptr<FunctionData> LanceScanDeserialize(Deserializer& deserializer,
                                              BoundTableFunction& function);
int64_t LanceReadaheadSetting(ClientContext& context, const char* name);
unique_ptr<GlobalTableFunctionState> LanceScanInitGlobal(ClientContext& context,
                                                         TableFunctionInitInput& input);
unique_ptr<LocalTableFunctionState> LanceScanLocalInit(ExecutionContext& context,
                                                       TableFunctionInitInput& input,
                                                       GlobalTableFunctionState* global_state);
void LanceMarkLocalFinished(LanceScanGlobalState& scan_state, LanceScanLocalState& local_state);
bool LanceScanOpenStream(ClientContext& context, const LanceScanBindData& bind_data,
                         LanceScanGlobalState& global_state, LanceScanLocalState& local_state);
[[noreturn]] void ThrowLancePushedPredicateFailure(const vector<string>& predicates,
                                                   const IOException& error);
bool LanceScanLoadNextBatch(LanceScanLocalState& local_state);
void DropStaleVectorTypes(DataChunk& chunk);
void LanceScanFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output);
InsertionOrderPreservingMap<string> LanceScanToString(TableFunctionToStringInput& input);
void LanceScanGetMetrics(TableFunctionGetMetricsInput& input);
LanceScanUnder FindLanceScanUnder(LogicalOperator& top, bool through_filters);
TableFunction LanceExecFunction();
void LanceExecPushdownOptimizer(OptimizerExtensionInput& input, unique_ptr<LogicalOperator>& plan);

}
