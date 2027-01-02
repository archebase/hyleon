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

#include "hyleon/sql/optimizer/lance_expr_ir.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/arrow_compat.hpp"
#include "hyleon/storage/ffi/exception_runner.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/scan/lance_scan_bind_data.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/merge.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace hyleon::storage {

using namespace ::duckdb;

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
  LanceMergeMemWalCompactionState(hyleon::storage::LanceTableEntry& table_p,
                                  vector<string> required_privileges_p);

  void Authorize(ClientContext& context) const;

  void AddTargetScan(hyleon::sql::LanceScanBindData& bind);

  void EnsureCompacted(ClientContext& context);

private:
  void CompactToBase(ClientContext& context);

private:
  hyleon::storage::LanceTableEntry& table;
  vector<string> required_privileges;
  vector<hyleon::sql::LanceScanBindData*> target_scans;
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

}  // namespace hyleon::storage
