#include "duckdb.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <cstdint>
#include <utility>
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/delete.hpp"
#include "hyleon/storage/transaction/insert.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::sql;

#include "hyleon/sql/operators/lance_delete_by_row_ids.hpp"

namespace hyleon::storage {

void LanceDeleteByRowIdsGlobalState::EnsureHandle(ClientContext& client,
                                                  const LanceTableEntry& table) {
  if (row_id_handle != nullptr) {
    return;
  }

  LanceReserveAppendOnlyMemWalBase(client, table);

  const LanceResolvedStorageOptions resolved = LanceResolvedStorageOptions::ForTable(client, table);
  open_path = resolved.OpenPath();
  option_keys = resolved.Keys();
  option_values = resolved.Values();

  LanceStorageOptionPointers option_pointers(option_keys, option_values);

  auto rc = lance_merge_begin_with_storage_options(
      open_path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
      kLanceDefaultMaxRowsPerFile, kLanceDefaultMaxRowsPerGroup, kLanceDefaultMaxBytesPerFile,
      LanceGetSessionHandle(client), &row_id_handle);
  if (rc != 0 || row_id_handle == nullptr) {
    throw IOException("Failed to start Lance DELETE transaction for '" + open_path + "'" +
                      LanceFormatErrorSuffix());
  }
}

SinkResultType PhysicalLanceDeleteByRowIds::Sink(ExecutionContext& context, DataChunk& chunk,
                                                 OperatorSinkInput& input) const {
  if (chunk.size() == 0) {
    return SinkResultType::NEED_MORE_INPUT;
  }

  vector<uint64_t> row_ids;
  string rowid_error;
  if (!TryExtractLanceRowIds(chunk.data[row_id_index], chunk.size(), row_ids, rowid_error)) {
    throw ConstraintException(rowid_error);
  }

  auto& gstate = input.global_state.Cast<LanceDeleteByRowIdsGlobalState>();
  lock_guard<mutex> const guard(gstate.lock);
  gstate.EnsureHandle(context.client, table);
  auto rc = lance_merge_add_delete_rowids(gstate.row_id_handle, row_ids.data(), row_ids.size());
  if (rc != 0) {
    throw IOException("Failed to add Lance DELETE row ids for '" + gstate.open_path + "'" +
                      LanceFormatErrorSuffix());
  }

  return SinkResultType::NEED_MORE_INPUT;
}

SinkFinalizeType PhysicalLanceDeleteByRowIds::Finalize([[maybe_unused]] Pipeline& pipeline,
                                                       [[maybe_unused]] Event& event,
                                                       ClientContext& context,
                                                       OperatorSinkFinalizeInput& input) const {
  auto& gstate = input.global_state.Cast<LanceDeleteByRowIdsGlobalState>();
  if (gstate.row_id_handle == nullptr) {
    return SinkFinalizeType::READY;
  }

  uint64_t deleted_rows = 0;
  if (lance_merge_deleted_rowids_count(gstate.row_id_handle, &deleted_rows) != 0) {
    throw IOException("Failed to read the Lance DELETE row count for '" + gstate.open_path + "'" +
                      LanceFormatErrorSuffix());
  }

  void* txn = nullptr;
  auto rc = lance_merge_finish_uncommitted(gstate.row_id_handle, &txn);
  gstate.row_id_handle = nullptr;
  string deleted_context;
  if (deleted_rows != 0) {
    deleted_context = StringUtil::Format(" (%llu rows deleted)", deleted_rows);
  }

  auto outcome = FinishLanceAppend(rc, txn, gstate.open_path, "DELETE", deleted_context);
  if (!outcome.error.empty()) {
    throw IOException(outcome.error);
  }

  gstate.deleted_rows = deleted_rows;

  CommitOrRegisterLanceAppend(context, table, std::move(gstate.open_path),
                              std::move(gstate.option_keys), std::move(gstate.option_values),
                              outcome, "modify_existing");
  return SinkFinalizeType::READY;
}

SourceResultType PhysicalLanceDeleteByRowIds::GetDataInternal(
    [[maybe_unused]] ExecutionContext& context, DataChunk& chunk,
    OperatorSourceInput& input) const {
  auto& state = input.global_state.Cast<LanceDeleteByRowIdsSourceState>();
  if (state.emitted) {
    return SourceResultType::FINISHED;
  }

  state.emitted = true;

  auto& gstate = sink_state->Cast<LanceDeleteByRowIdsGlobalState>();
  LanceEmitRowCount(chunk, NumericCast<int64_t>(gstate.deleted_rows));
  return SourceResultType::FINISHED;
}

PhysicalOperator* PlanLanceDeleteByRowIds(PhysicalPlanGenerator& planner, LogicalDelete& op,
                                          LanceTableEntry& table,
                                          PhysicalOperator* prebuilt_child) {
  if (op.children.size() != 1 || !op.children[0]) {
    return nullptr;
  }

  if (op.expressions.empty() ||
      op.expressions[0]->GetExpressionClass() != ExpressionClass::BOUND_REF) {
    return nullptr;
  }

  auto row_id_index = op.expressions[0]->Cast<BoundReferenceExpression>().Index();
  auto& child_plan =
      prebuilt_child != nullptr ? *prebuilt_child : planner.CreatePlan(*op.children[0]);
  if (row_id_index >= child_plan.types.size() ||
      child_plan.types[row_id_index] != LogicalType::ROW_TYPE) {
    return nullptr;
  }

  auto& del = planner.Make<PhysicalLanceDeleteByRowIds>(row_id_index, op.types, table,
                                                        op.estimated_cardinality);
  del.children.push_back(child_plan);
  return &del;
}

}  // namespace hyleon::storage
