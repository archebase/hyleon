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
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge_internal.hpp"

#include <cstdint>
#include <exception>
#include <utility>

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::transaction {

namespace {
void AppendMergeReturningRows(ClientContext& context, ColumnDataCollection& collection,
                              DataChunk& rows, const string& merge_action) {
  if (rows.size() == 0) {
    return;
  }

  vector<LogicalType> output_types = rows.GetTypes();
  output_types.push_back(LogicalType::VARCHAR);

  DataChunk out;
  out.Initialize(context, output_types);
  out.SetChildCardinality(rows.size());

  for (idx_t c = 0; c < rows.ColumnCount(); c++) {
    out.data[c].Reference(rows.data[c]);
  }
  out.data[rows.ColumnCount()].Reference(Value(merge_action), count_t(rows.size()));

  collection.Append(out);
}

void AddInsertChunkToMergeHandle(void* merge_handle, DataChunk& chunk,
                                 const vector<LogicalType>& table_column_types,
                                 ClientContext& context) {
  if (chunk.size() == 0) {
    return;
  }

  auto array = LanceChunkToArrowArray(context, chunk, table_column_types);

  auto rc = lance_merge_add_insert_batch(merge_handle, static_cast<void*>(array.get()));

  if (rc != 0) {
    throw IOException("Failed to add MERGE insert batch to Lance transaction" +
                      LanceFormatErrorSuffix());
  }
}

void ConvertArrowArrayToDuckDataChunk(ClientContext& context, ArrowArrayWrapper& arrow_chunk,
                                      ArrowSchema& schema, DataChunk& out,
                                      const vector<LogicalType>& types) {
  ArrowTableSchema arrow_table;
  ArrowTableFunction::PopulateArrowTableSchema(context, arrow_table, schema);

  auto owned = make_uniq<ArrowArrayWrapper>();
  owned->arrow_array = arrow_chunk.arrow_array;
  arrow_chunk.arrow_array.release = nullptr;

  ArrowScanLocalState scan_state(std::move(owned), context);

  out.Reset();
  out.Initialize(context, types);
  out.SetChildCardinality(NumericCast<idx_t>(scan_state.chunk->arrow_array.length));
  ArrowTableFunction::ArrowToDuckDB(scan_state, arrow_table.GetColumns(), out, true,
                                    DConstants::INVALID_INDEX);
}
}

LanceMergeMemWalCompactionState::LanceMergeMemWalCompactionState(
    LanceTableEntry& table_p, vector<string> required_privileges_p)
    : table(table_p), required_privileges(std::move(required_privileges_p)) {}

void LanceMergeMemWalCompactionState::Authorize(ClientContext& context) const {
  for (const auto& privilege : required_privileges) {
    LanceAuthorizeTableWrite(context, table, privilege, privilege);
  }
}

void LanceMergeMemWalCompactionState::AddTargetScan(LanceScanBindData& bind) {
  target_scans.push_back(&bind);
}

void LanceMergeMemWalCompactionState::EnsureCompacted(ClientContext& context) {
  transaction_t const query = Transaction::Get(context, table.catalog).active_query.load();
  lock_guard<mutex> const guard(lock);
  if (compacted && compacted_query == query) {
    if (!failure.empty()) {
      throw IOException(failure);
    }
    return;
  }
  compacted = true;
  compacted_query = query;
  failure.clear();
  try {
    CompactToBase(context);
  } catch (std::exception& ex) {
    failure = ex.what();
    throw;
  }
}

void LanceMergeMemWalCompactionState::CompactToBase(ClientContext& context) {
  auto alter = LanceBeginTrackedTableAlter(context, table);
  string display_uri;
  LanceDatasetHandle dataset = LanceOpenTableDataset(context, table, display_uri);
  if (!dataset) {
    throw IOException("Failed to open Lance dataset for MERGE: " + display_uri +
                      LanceFormatErrorSuffix());
  }
  if (!LanceDatasetMemWalEnabled(dataset.Handle())) {
    alter.Finish(context, table.DatasetUri());
    return;
  }
  char* metrics = nullptr;
  const auto options = LanceMemWalCompactionOptionsJson(!context.transaction.IsAutoCommit());
  auto const rc = lance_dataset_optimize_with_options(dataset.Handle(), options.c_str(), &metrics);
  LanceFreeFfiString(metrics);
  if (rc != 0) {
    alter.Settle(context, table.DatasetUri());
    const string message = "Failed to compact Lance MemWAL generations before MERGE for '" +
                           display_uri + "'" + LanceFormatErrorSuffix();
    LanceThrowIfOptimisticConflict(message);
    throw IOException(message);
  }
  dataset = LanceDatasetHandle();
  LanceInvalidateDatasetCacheForTable(context, table);
  alter.Finish(context, table.DatasetUri());
  for (auto* scan : target_scans) {
    string scan_display_uri;
    bool cache_hit = false;
    auto entry = LanceGetOrOpenDatasetEntryForTable(context, table, scan_display_uri, &cache_hit);
    if (!entry) {
      throw IOException(
          "Failed to reopen Lance dataset after MERGE MemWAL "
          "compaction for '" +
          scan_display_uri + "'" + LanceFormatErrorSuffix());
    }
    scan->dataset_entry = std::move(entry);
    scan->dataset = scan->dataset_entry->Handle();
    scan->dataset_cache_hit = cache_hit;
    scan->mem_wal_enabled = LanceDatasetMemWalEnabled(scan->dataset);
    scan->row_count = optional_idx::Invalid();
  }
}

LanceMergeGlobalState::LanceMergeGlobalState(ClientContext& context_p,
                                             const PhysicalLanceMergeInto& op_p)
    : context(context_p),
      op(op_p),
      return_collection(
          context_p, op_p.return_chunk ? op_p.types : vector<LogicalType>{LogicalType::BIGINT}) {}

LanceMergeGlobalState::~LanceMergeGlobalState() {
  if (merge_handle != nullptr) {
    lance_merge_abort(merge_handle);
    merge_handle = nullptr;
  }
  take_dataset = LanceDatasetHandle();
}

void LanceMergeGlobalState::EnsureMergeHandle(ClientContext& context) {
  if (merge_handle != nullptr) {
    return;
  }

  const LanceResolvedStorageOptions resolved =
      LanceResolvedStorageOptions::ForTable(context, op.table);
  display_uri = resolved.DisplayUri();
  open_path = resolved.OpenPath();
  option_keys = resolved.Keys();
  option_values = resolved.Values();

  LanceStorageOptionPointers option_pointers(option_keys, option_values);

  auto rc = lance_merge_begin_with_storage_options(
      open_path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
      kLanceDefaultMaxRowsPerFile, kLanceDefaultMaxRowsPerGroup, kLanceDefaultMaxBytesPerFile,
      LanceGetSessionHandle(context), &merge_handle);
  if (rc != 0 || (merge_handle == nullptr)) {
    throw IOException("Failed to start Lance MERGE transaction for '" + open_path + "'" +
                      LanceFormatErrorSuffix());
  }
}

void LanceMergeGlobalState::EnsureTakeDataset(ClientContext& context) {
  if (take_dataset) {
    return;
  }

  take_dataset = LanceOpenTableDataset(context, op.table, display_uri);
  if (!take_dataset) {
    throw IOException("Failed to open Lance dataset for MERGE row fetch: " + display_uri +
                      LanceFormatErrorSuffix());
  }
}

void LanceMergeGlobalState::AddDeleteRowIds(const vector<uint64_t>& row_ids) const {
  if (row_ids.empty()) {
    return;
  }
  auto rc = lance_merge_add_delete_rowids(merge_handle, row_ids.data(), row_ids.size());
  if (rc != 0) {
    throw IOException("Failed to add MERGE delete rowids for '" + open_path + "'" +
                      LanceFormatErrorSuffix());
  }
}

template <class FUNC>
void LanceMergeGlobalState::ForEachTakenChunk(ClientContext& context,
                                              const vector<uint64_t>& row_ids, const FUNC& fn) {
  if (row_ids.empty()) {
    return;
  }

  EnsureTakeDataset(context);

  vector<const char*> column_ptrs = LanceStringPointerArray(op.table_column_names);

  auto* stream = lance_create_dataset_take_stream(
      take_dataset.Handle(), row_ids.data(), row_ids.size(),
      column_ptrs.empty() ? nullptr : column_ptrs.data(), column_ptrs.size(), false);
  if (!stream) {
    throw IOException("Failed to create Lance take stream for MERGE" + LanceFormatErrorSuffix());
  }

  idx_t taken_rows = 0;
  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      while (true) {
        OwnedArrowBatch batch;
        if (!LanceNextStreamBatchToArrowChunk(stream, batch)) {
          break;
        }

        batch.CoerceLanceColumns();

        DataChunk taken;
        ConvertArrowArrayToDuckDataChunk(context, *batch.chunk, batch.Schema(), taken,
                                         op.table_column_types);

        fn(taken, taken_rows);
        taken_rows += taken.size();
      }
    } catch (...) {
      lance_close_stream(stream);
      throw;
    }
  });

  lance_close_stream(stream);

  if (taken_rows != row_ids.size()) {
    throw IOException("Lance MERGE take returned unexpected row count: " + to_string(taken_rows) +
                      " rows for " + to_string(row_ids.size()) + " requested rowids");
  }
}

LanceMergeLocalState::LanceMergeLocalState(ExecutionContext& context,
                                           const PhysicalLanceMergeInto& op)
    : matched_sel(STANDARD_VECTOR_SIZE),
      not_matched_by_target_sel(STANDARD_VECTOR_SIZE),
      not_matched_by_source_sel(STANDARD_VECTOR_SIZE),
      current_sel(STANDARD_VECTOR_SIZE),
      selected_sel(STANDARD_VECTOR_SIZE),
      remaining_sel(STANDARD_VECTOR_SIZE) {
  for (const auto& action : op.actions) {
    LanceMergeActionLocalState action_state;
    if (action->condition) {
      action_state.condition_executor =
          make_uniq<ExpressionExecutor>(context.client, *action->condition);
    }
    if (!action->expressions.empty()) {
      action_state.value_executor =
          make_uniq<ExpressionExecutor>(context.client, action->expressions);
      vector<LogicalType> value_types;
      value_types.reserve(action->expressions.size());
      for (auto& expr : action->expressions) {
        value_types.push_back(expr->GetReturnType());
      }
      action_state.value_chunk = make_uniq<DataChunk>();
      action_state.value_chunk->Initialize(context.client, value_types);
    }
    action_states.push_back(std::move(action_state));
  }

  sliced_chunk = make_uniq<DataChunk>();
  sliced_chunk->Initialize(context.client, op.children[0].get().types);
}

void PhysicalLanceMergeInto::ComputeMatches(LanceMergeLocalState& local_state,
                                            DataChunk& chunk) const {
  local_state.matched_count = 0;
  local_state.not_matched_by_target_count = 0;
  local_state.not_matched_by_source_count = 0;

  UnifiedVectorFormat rowid_data;
  chunk.data[row_id_index].ToUnifiedFormat(rowid_data);

  if (source_marker.IsValid()) {
    UnifiedVectorFormat source_data;
    chunk.data[source_marker.GetIndex()].ToUnifiedFormat(source_data);
    for (idx_t i = 0; i < chunk.size(); i++) {
      auto source_idx = source_data.sel->get_index(i);
      auto rowid_idx = rowid_data.sel->get_index(i);

      if (!source_data.validity.RowIsValid(source_idx)) {
        local_state.not_matched_by_source_sel.set_index(local_state.not_matched_by_source_count++,
                                                        i);
      } else if (!rowid_data.validity.RowIsValid(rowid_idx)) {
        local_state.not_matched_by_target_sel.set_index(local_state.not_matched_by_target_count++,
                                                        i);
      } else {
        local_state.matched_sel.set_index(local_state.matched_count++, i);
      }
    }
  } else {
    for (idx_t i = 0; i < chunk.size(); i++) {
      auto rowid_idx = rowid_data.sel->get_index(i);
      if (rowid_data.validity.RowIsValid(rowid_idx)) {
        local_state.matched_sel.set_index(local_state.matched_count++, i);
      } else {
        local_state.not_matched_by_target_sel.set_index(local_state.not_matched_by_target_count++,
                                                        i);
      }
    }
  }
}

optional_ptr<DataChunk> PhysicalLanceMergeInto::SliceActionInput(
    [[maybe_unused]] ClientContext& context, DataChunk& chunk, const SelectionVector& sel,
    idx_t count, LanceMergeLocalState& local_state) {
  if (count == 0) {
    return nullptr;
  }
  local_state.sliced_chunk->Reset();
  local_state.sliced_chunk->Slice(chunk, sel, count);
  return local_state.sliced_chunk.get();
}

void PhysicalLanceMergeInto::HandleMergeUpdateRows(ExecutionContext& context,
                                                   DataChunk& input_chunk, DataChunk& update_values,
                                                   const LanceMergeAction& action,
                                                   LanceMergeGlobalState& gstate) const {
  if (action.update_columns.size() != update_values.ColumnCount()) {
    throw InternalException("Lance MERGE UPDATE values column count does not match target columns");
  }

  vector<uint64_t> row_ids;
  string rowid_error;
  if (!TryExtractLanceRowIds(input_chunk.data[row_id_index], input_chunk.size(), row_ids,
                             rowid_error)) {
    throw ConstraintException(rowid_error);
  }

  if (return_chunk) {
    gstate.ForEachTakenChunk(context.client, row_ids, [&](DataChunk& taken, idx_t row_offset) {
      DataChunk patched;
      patched.Initialize(context.client, table_column_types);
      patched.SetChildCardinality(taken.size());
      for (idx_t c = 0; c < table_column_types.size(); c++) {
        patched.data[c].Reference(taken.data[c]);
      }
      for (idx_t update_col_idx = 0; update_col_idx < action.update_columns.size();
           update_col_idx++) {
        auto physical_col_idx = action.update_columns[update_col_idx].index;
        if (physical_col_idx >= patched.ColumnCount()) {
          throw InternalException("Lance MERGE UPDATE target column index is out of range");
        }
        for (idx_t row_idx = 0; row_idx < taken.size(); row_idx++) {
          auto update_row_idx = row_offset + row_idx;
          patched.data[physical_col_idx].SetValue(
              row_idx, update_values.data[update_col_idx].GetValue(update_row_idx));
        }
      }
      AppendMergeReturningRows(context.client, gstate.return_collection, patched, "UPDATE");
    });
  }

  vector<uint64_t> unique_row_ids;
  vector<idx_t> unique_input_idxs;
  unique_row_ids.reserve(row_ids.size());
  unique_input_idxs.reserve(row_ids.size());
  for (idx_t i = 0; i < row_ids.size(); i++) {
    auto row_id = row_ids[i];
    if (gstate.mutated_target_rowids.insert(row_id).second) {
      unique_row_ids.push_back(row_id);
      unique_input_idxs.push_back(i);
    }
  }

  if (unique_row_ids.empty()) {
    gstate.changed_rows += input_chunk.size();
    return;
  }

  gstate.EnsureMergeHandle(context.client);
  gstate.AddDeleteRowIds(unique_row_ids);

  gstate.ForEachTakenChunk(context.client, unique_row_ids, [&](DataChunk& taken, idx_t row_offset) {
    DataChunk patched;
    patched.Initialize(context.client, table_column_types);
    patched.SetChildCardinality(taken.size());
    for (idx_t c = 0; c < table_column_types.size(); c++) {
      patched.data[c].Reference(taken.data[c]);
    }

    for (idx_t update_col_idx = 0; update_col_idx < action.update_columns.size();
         update_col_idx++) {
      auto physical_col_idx = action.update_columns[update_col_idx].index;
      if (physical_col_idx >= patched.ColumnCount()) {
        throw InternalException("Lance MERGE UPDATE target column index is out of range");
      }
      for (idx_t row_idx = 0; row_idx < taken.size(); row_idx++) {
        auto update_row_offset = row_offset + row_idx;
        if (update_row_offset >= unique_input_idxs.size()) {
          throw InternalException("Lance MERGE UPDATE row offset is out of range");
        }
        auto update_row_idx = unique_input_idxs[update_row_offset];
        patched.data[physical_col_idx].SetValue(
            row_idx, update_values.data[update_col_idx].GetValue(update_row_idx));
      }
    }

    AddInsertChunkToMergeHandle(gstate.merge_handle, patched, table_column_types, context.client);
  });

  gstate.changed_rows += input_chunk.size();
}

void PhysicalLanceMergeInto::HandleMergeInsertRows(ExecutionContext& context,
                                                   DataChunk& insert_values,
                                                   LanceMergeGlobalState& gstate) const {
  if (insert_values.ColumnCount() != table_column_types.size()) {
    throw InternalException("Lance MERGE INSERT values column count does not match table schema");
  }

  gstate.EnsureMergeHandle(context.client);
  AddInsertChunkToMergeHandle(gstate.merge_handle, insert_values, table_column_types,
                              context.client);

  if (return_chunk) {
    AppendMergeReturningRows(context.client, gstate.return_collection, insert_values, "INSERT");
  }

  gstate.changed_rows += insert_values.size();
}

void PhysicalLanceMergeInto::HandleMergeDeleteRows(ExecutionContext& context,
                                                   DataChunk& input_chunk,
                                                   LanceMergeGlobalState& gstate) const {
  vector<uint64_t> row_ids;
  string rowid_error;
  if (!TryExtractLanceRowIds(input_chunk.data[row_id_index], input_chunk.size(), row_ids,
                             rowid_error)) {
    throw ConstraintException(rowid_error);
  }

  vector<uint64_t> unique_row_ids;
  unique_row_ids.reserve(row_ids.size());
  for (auto row_id : row_ids) {
    if (gstate.mutated_target_rowids.insert(row_id).second) {
      unique_row_ids.push_back(row_id);
    }
  }

  if (unique_row_ids.empty()) {
    gstate.changed_rows += input_chunk.size();
    return;
  }

  if (return_chunk) {
    gstate.ForEachTakenChunk(context.client, unique_row_ids, [&](DataChunk& taken, idx_t) {
      AppendMergeReturningRows(context.client, gstate.return_collection, taken, "DELETE");
    });
  }

  gstate.EnsureMergeHandle(context.client);
  gstate.AddDeleteRowIds(unique_row_ids);
  gstate.changed_rows += input_chunk.size();
}

void PhysicalLanceMergeInto::HandleMergeErrorRows(ExecutionContext& context, DataChunk& input_chunk,
                                                  const LanceMergeAction& action,
                                                  LanceMergeActionLocalState& action_state,
                                                  MergeActionCondition condition) {
  string merge_condition;
  merge_condition += MergeQueryNode::ActionConditionToString(condition);
  if (action.condition) {
    merge_condition += " AND " + action.condition->ToString();
  }

  if (!action.expressions.empty()) {
    if (!action_state.value_executor || !action_state.value_chunk) {
      throw InternalException("Lance MERGE ERROR action missing executor");
    }
    action_state.value_chunk->Reset();
    action_state.value_executor->Execute(input_chunk, *action_state.value_chunk);
    if (action_state.value_chunk->size() > 0 && action_state.value_chunk->ColumnCount() > 0) {
      merge_condition += ": " + action_state.value_chunk->data[0].GetValue(0).ToString();
    }
  }

  (void)context;
  throw ConstraintException("Merge error condition %s", merge_condition);
}

void PhysicalLanceMergeInto::HandleActionRows(ExecutionContext& context, DataChunk& input_chunk,
                                              const LanceMergeAction& action,
                                              LanceMergeActionLocalState& action_state,
                                              MergeActionCondition condition,
                                              LanceMergeGlobalState& gstate) const {
  switch (action.action_type) {
    case MergeActionType::MERGE_UPDATE: {
      if (!action_state.value_executor || !action_state.value_chunk) {
        throw InternalException("Lance MERGE UPDATE action missing executor");
      }
      action_state.value_chunk->Reset();
      action_state.value_executor->Execute(input_chunk, *action_state.value_chunk);
      HandleMergeUpdateRows(context, input_chunk, *action_state.value_chunk, action, gstate);
      break;
    }
    case MergeActionType::MERGE_DELETE:
      HandleMergeDeleteRows(context, input_chunk, gstate);
      break;
    case MergeActionType::MERGE_INSERT: {
      if (!action_state.value_executor || !action_state.value_chunk) {
        throw InternalException("Lance MERGE INSERT action missing executor");
      }
      action_state.value_chunk->Reset();
      action_state.value_executor->Execute(input_chunk, *action_state.value_chunk);
      HandleMergeInsertRows(context, *action_state.value_chunk, gstate);
      break;
    }
    case MergeActionType::MERGE_DO_NOTHING:
      break;
    case MergeActionType::MERGE_ERROR:
      HandleMergeErrorRows(context, input_chunk, action, action_state, condition);
      break;
    default:
      throw InternalException("Unsupported Lance MERGE action type");
  }
}

void PhysicalLanceMergeInto::ProcessMatchedRows(ExecutionContext& context, DataChunk& chunk,
                                                const SelectionVector& initial_sel,
                                                idx_t initial_count,
                                                const LanceMergeActionRange& range,
                                                LanceMergeGlobalState& gstate,
                                                LanceMergeLocalState& lstate) const {
  if (initial_count == 0) {
    return;
  }

  auto current_count = initial_count;
  lstate.current_sel.Initialize(initial_sel);

  for (idx_t action_idx = range.start; action_idx < range.end; action_idx++) {
    if (current_count == 0) {
      break;
    }

    auto& action = *actions[action_idx];
    auto& action_state = lstate.action_states[action_idx];

    const SelectionVector* action_sel = &lstate.current_sel;
    idx_t action_count = current_count;

    if (action.condition) {
      if (!action_state.condition_executor) {
        throw InternalException("Lance MERGE action missing condition executor");
      }

      action_count = action_state.condition_executor->SelectExpression(
          chunk, lstate.selected_sel, lstate.remaining_sel, lstate.current_sel, current_count);
      action_sel = &lstate.selected_sel;
    }

    if (action_count == 0) {
      continue;
    }

    auto input_chunk_opt =
        SliceActionInput(context.client, chunk, *action_sel, action_count, lstate);
    if (!input_chunk_opt) {
      continue;
    }

    auto& input_chunk = *input_chunk_opt;
    HandleActionRows(context, input_chunk, action, action_state, range.condition, gstate);

    if (action.condition) {
      current_count -= action_count;
      lstate.current_sel.Initialize(lstate.remaining_sel);
    } else {
      break;
    }
  }
}

SinkResultType PhysicalLanceMergeInto::Sink(ExecutionContext& context, DataChunk& chunk,
                                            OperatorSinkInput& input) const {
  if (chunk.size() == 0) {
    return SinkResultType::NEED_MORE_INPUT;
  }

  auto& gstate = input.global_state.Cast<LanceMergeGlobalState>();
  auto& lstate = input.local_state.Cast<LanceMergeLocalState>();

  ComputeMatches(lstate, chunk);

  auto matched_range = GetRangeIndex(MergeActionCondition::WHEN_MATCHED);
  ProcessMatchedRows(context, chunk, lstate.matched_sel, lstate.matched_count,
                     action_ranges[matched_range], gstate, lstate);

  auto by_target_range = GetRangeIndex(MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET);
  ProcessMatchedRows(context, chunk, lstate.not_matched_by_target_sel,
                     lstate.not_matched_by_target_count, action_ranges[by_target_range], gstate,
                     lstate);

  auto by_source_range = GetRangeIndex(MergeActionCondition::WHEN_NOT_MATCHED_BY_SOURCE);
  ProcessMatchedRows(context, chunk, lstate.not_matched_by_source_sel,
                     lstate.not_matched_by_source_count, action_ranges[by_source_range], gstate,
                     lstate);

  return SinkResultType::NEED_MORE_INPUT;
}

SinkFinalizeType PhysicalLanceMergeInto::Finalize([[maybe_unused]] Pipeline& pipeline,
                                                  [[maybe_unused]] Event& event,
                                                  ClientContext& context,
                                                  OperatorSinkFinalizeInput& input) const {
  auto& gstate = input.global_state.Cast<LanceMergeGlobalState>();
  if (gstate.merge_handle == nullptr) {
    return SinkFinalizeType::READY;
  }

  void* txn = nullptr;
  auto rc = lance_merge_finish_uncommitted(gstate.merge_handle, &txn);
  gstate.merge_handle = nullptr;
  auto outcome = FinishLanceAppend(rc, txn, gstate.open_path, "MERGE", "");
  if (!outcome.error.empty()) {
    throw IOException(outcome.error);
  }

  CommitOrRegisterLanceAppend(context, table, std::move(gstate.open_path),
                              std::move(gstate.option_keys), std::move(gstate.option_values),
                              outcome, "modify_existing");
  return SinkFinalizeType::READY;
}

SourceResultType PhysicalLanceMergeInto::GetDataInternal([[maybe_unused]] ExecutionContext& context,
                                                         DataChunk& chunk,
                                                         OperatorSourceInput& input) const {
  auto& gstate = sink_state->Cast<LanceMergeGlobalState>();
  auto& source_state = input.global_state.Cast<LanceMergeSourceState>();

  if (!return_chunk) {
    if (source_state.emitted) {
      return SourceResultType::FINISHED;
    }
    source_state.emitted = true;
    LanceEmitRowCount(chunk, NumericCast<int64_t>(gstate.changed_rows));
    return SourceResultType::FINISHED;
  }

  gstate.return_collection.Scan(source_state.scan_state, chunk);
  if (chunk.size() == 0) {
    return SourceResultType::FINISHED;
  }
  return SourceResultType::HAVE_MORE_OUTPUT;
}

}
