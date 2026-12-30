#pragma once

#include "duckdb.hpp"

#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/planner/expression/bound_default_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/transaction/transaction.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace duckdb::hyleon::storage::lance::transaction {

struct LanceMergeAction {
  MergeActionType action_type{};
  unique_ptr<Expression> condition;
  vector<PhysicalIndex> update_columns;
  vector<unique_ptr<Expression>> expressions;
};

struct LanceMergeActionRange {
  MergeActionCondition condition{};
  idx_t start = 0;
  idx_t end = 0;
};

class LanceMergeMemWalCompactionState {
public:
  LanceMergeMemWalCompactionState(catalog::LanceTableEntry& table_p,
                                  vector<string> required_privileges_p);

  void Authorize(ClientContext& context) const;

  void AddTargetScan(operators::lance::LanceScanBindData& bind);

  void EnsureCompacted(ClientContext& context);

private:
  void CompactToBase(ClientContext& context);

private:
  catalog::LanceTableEntry& table;
  vector<string> required_privileges;
  vector<operators::lance::LanceScanBindData*> target_scans;
  mutex lock;
  bool compacted = false;
  transaction_t compacted_query = 0;
  string failure;
};

class PhysicalLanceMergeInto;

class LanceMergeGlobalState : public GlobalSinkState {
public:
  LanceMergeGlobalState(ClientContext& context_p, const PhysicalLanceMergeInto& op_p);

  ~LanceMergeGlobalState() override;
  LanceMergeGlobalState(const LanceMergeGlobalState&) = delete;
  LanceMergeGlobalState& operator=(const LanceMergeGlobalState&) = delete;
  LanceMergeGlobalState(LanceMergeGlobalState&&) = delete;
  LanceMergeGlobalState& operator=(LanceMergeGlobalState&&) = delete;

  void EnsureMergeHandle(ClientContext& context);
  void EnsureTakeDataset(ClientContext& context);
  void AddDeleteRowIds(const vector<uint64_t>& row_ids) const;

  template <class FUNC>
  void ForEachTakenChunk(ClientContext& context, const vector<uint64_t>& row_ids, const FUNC& fn);

public:
  ClientContext& context;
  const PhysicalLanceMergeInto& op;

  idx_t changed_rows = 0;
  unordered_set<uint64_t> mutated_target_rowids;

  string display_uri;
  string open_path;
  vector<string> option_keys;
  vector<string> option_values;

  void* merge_handle = nullptr;
  LanceDatasetHandle take_dataset;

  ColumnDataCollection return_collection;
};

struct LanceMergeActionLocalState {
  unique_ptr<ExpressionExecutor> condition_executor;
  unique_ptr<ExpressionExecutor> value_executor;
  unique_ptr<DataChunk> value_chunk;
};

class LanceMergeLocalState : public LocalSinkState {
public:
  LanceMergeLocalState(ExecutionContext& context, const PhysicalLanceMergeInto& op);

public:
  vector<LanceMergeActionLocalState> action_states;

  SelectionVector matched_sel;
  SelectionVector not_matched_by_target_sel;
  SelectionVector not_matched_by_source_sel;

  SelectionVector current_sel;
  SelectionVector selected_sel;
  SelectionVector remaining_sel;

  idx_t matched_count = 0;
  idx_t not_matched_by_target_count = 0;
  idx_t not_matched_by_source_count = 0;

  unique_ptr<DataChunk> sliced_chunk;
};

class LanceMergeSourceState : public GlobalSourceState {
public:
  explicit LanceMergeSourceState(LanceMergeGlobalState& sink_state, bool return_chunk_p)
      : return_chunk(return_chunk_p) {
    if (return_chunk) {
      sink_state.return_collection.InitializeScan(scan_state);
    }
  }

  bool return_chunk = false;
  bool emitted = false;
  ColumnDataScanState scan_state;
};

class PhysicalLanceMergeInto final : public PhysicalOperator {
public:
  PhysicalLanceMergeInto(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                         catalog::LanceTableEntry& table_p, vector<string> table_column_names_p,
                         vector<LogicalType> table_column_types_p,
                         vector<unique_ptr<LanceMergeAction>> actions_p,
                         vector<string> required_privileges_p,
                         vector<LanceMergeActionRange> action_ranges_p, idx_t row_id_index_p,
                         optional_idx source_marker_p, bool return_chunk_p,
                         idx_t estimated_cardinality,
                         shared_ptr<LanceMergeMemWalCompactionState> compaction_state_p)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        table_column_names(std::move(table_column_names_p)),
        table_column_types(std::move(table_column_types_p)),
        actions(std::move(actions_p)),
        required_privileges(std::move(required_privileges_p)),
        action_ranges(std::move(action_ranges_p)),
        row_id_index(row_id_index_p),
        source_marker(source_marker_p),
        return_chunk(return_chunk_p),
        compaction_state(std::move(compaction_state_p)) {}

  [[nodiscard]] bool IsSink() const override {
    return true;
  }
  [[nodiscard]] bool IsSource() const override {
    return true;
  }
  [[nodiscard]] bool ParallelSink() const override {
    return false;
  }

  unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext& context) const override {
    for (const auto& privilege : required_privileges) {
      catalog::LanceAuthorizeTableWrite(context, table, privilege, privilege);
    }
    if (compaction_state) {
      compaction_state->EnsureCompacted(context);
    }
    return make_uniq<LanceMergeGlobalState>(context, *this);
  }

  unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext& context) const override {
    return make_uniq<LanceMergeLocalState>(context, *this);
  }

  SinkResultType Sink(ExecutionContext& context, DataChunk& chunk,
                      OperatorSinkInput& input) const override;

  SinkCombineResultType Combine([[maybe_unused]] ExecutionContext& context,
                                [[maybe_unused]] OperatorSinkCombineInput& input) const override {
    return SinkCombineResultType::FINISHED;
  }

  SinkFinalizeType Finalize(Pipeline& pipeline, Event& event, ClientContext& context,
                            OperatorSinkFinalizeInput& input) const override;

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    auto& sink = sink_state->Cast<LanceMergeGlobalState>();
    return make_uniq<LanceMergeSourceState>(sink, return_chunk);
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override;

  [[nodiscard]] string GetName() const override {
    return "LanceMergeInto";
  }

  [[nodiscard]] idx_t GetRangeIndex(MergeActionCondition condition) const {
    for (idx_t i = 0; i < action_ranges.size(); i++) {
      if (action_ranges[i].condition == condition) {
        return i;
      }
    }
    throw InternalException("Lance MERGE missing action range");
  }

private:
  void ComputeMatches(LanceMergeLocalState& local_state, DataChunk& chunk) const;

  static optional_ptr<DataChunk> SliceActionInput(ClientContext& context, DataChunk& chunk,
                                                  const SelectionVector& sel, idx_t count,
                                                  LanceMergeLocalState& local_state);

  void ProcessMatchedRows(ExecutionContext& context, DataChunk& chunk,
                          const SelectionVector& initial_sel, idx_t initial_count,
                          const LanceMergeActionRange& range, LanceMergeGlobalState& gstate,
                          LanceMergeLocalState& lstate) const;

  void HandleActionRows(ExecutionContext& context, DataChunk& input_chunk,
                        const LanceMergeAction& action, LanceMergeActionLocalState& action_state,
                        MergeActionCondition condition, LanceMergeGlobalState& gstate) const;

  void HandleMergeUpdateRows(ExecutionContext& context, DataChunk& input_chunk,
                             DataChunk& update_values, const LanceMergeAction& action,
                             LanceMergeGlobalState& gstate) const;

  void HandleMergeInsertRows(ExecutionContext& context, DataChunk& insert_values,
                             LanceMergeGlobalState& gstate) const;

  void HandleMergeDeleteRows(ExecutionContext& context, DataChunk& input_chunk,
                             LanceMergeGlobalState& gstate) const;

  static void HandleMergeErrorRows(ExecutionContext& context, DataChunk& input_chunk,
                                   const LanceMergeAction& action,
                                   LanceMergeActionLocalState& action_state,
                                   MergeActionCondition condition);

public:
  catalog::LanceTableEntry& table;
  vector<string> table_column_names;
  vector<LogicalType> table_column_types;
  vector<unique_ptr<LanceMergeAction>> actions;
  vector<string> required_privileges;
  vector<LanceMergeActionRange> action_ranges;
  idx_t row_id_index;
  optional_idx source_marker;
  bool return_chunk;
  shared_ptr<LanceMergeMemWalCompactionState> compaction_state;
};

}
