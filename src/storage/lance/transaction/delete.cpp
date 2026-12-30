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
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/delete.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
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

bool TryCollectDeleteFilterPredicates(LogicalOperator& node, vector<const Expression*>& out,
                                      string& out_error) {
  switch (node.type) {
    case LogicalOperatorType::LOGICAL_FILTER: {
      auto& filter = node.Cast<LogicalFilter>();
      for (auto& expr : filter.expressions) {
        out.push_back(expr.get());
      }

      break;
    }

    case LogicalOperatorType::LOGICAL_PROJECTION:
      break;
    case LogicalOperatorType::LOGICAL_GET:
      return true;
    default:
      out_error = "unsupported DELETE plan shape: " + node.GetName();
      return false;
  }

  if (node.children.size() != 1) {
    out_error = "unsupported DELETE plan: expected 1 child, got " + to_string(node.children.size());
    return false;
  }

  auto* child = node.children[0].get();
  if (child == nullptr) {
    out_error = "unsupported DELETE plan: null child operator";
    return false;
  }

  return TryCollectDeleteFilterPredicates(*child, out, out_error);
}

bool TryFindDeleteLogicalGet(LogicalOperator& node, LogicalGet*& out_get, string& out_error) {
  if (node.type == LogicalOperatorType::LOGICAL_GET) {
    auto& get = node.Cast<LogicalGet>();
    if (get.function.GetName() != "__lance_table_scan") {
      out_error = "unsupported DELETE plan: expected a Lance table scan, got " +
                  get.function.GetName().GetIdentifierName();
      return false;
    }

    out_get = &get;
    return true;
  }

  if (node.children.size() != 1) {
    out_error = "unsupported DELETE plan: expected 1 child, got " + to_string(node.children.size());
    return false;
  }

  auto* child = node.children[0].get();
  if (child == nullptr) {
    out_error = "unsupported DELETE plan: null child operator";
    return false;
  }

  return TryFindDeleteLogicalGet(*child, out_get, out_error);
}

bool TryBuildLanceDeleteFilterIR(LogicalDelete& op, string& out_filter_ir, string& out_error) {
  out_filter_ir.clear();
  out_error.clear();

  if (op.children.size() != 1) {
    out_error = "unsupported DELETE plan: expected 1 child, got " + to_string(op.children.size());
    return false;
  }

  auto* child = op.children[0].get();
  if (child == nullptr) {
    out_error = "unsupported DELETE plan: null child operator";
    return false;
  }

  LogicalGet* get = nullptr;
  if (!TryFindDeleteLogicalGet(*child, get, out_error)) {
    return false;
  }

  if (get == nullptr) {
    out_error = "unsupported DELETE plan: missing LogicalGet";
    return false;
  }

  vector<string> names;
  vector<LogicalType> types;
  names.reserve(op.table.GetColumns().PhysicalColumnCount());
  types.reserve(op.table.GetColumns().PhysicalColumnCount());
  for (const auto& col : op.table.GetColumns().Physical()) {
    names.push_back(col.Name().GetIdentifierName());
    types.push_back(col.Type());
  }

  vector<string> parts;

  vector<ColumnIndex> column_indexes = get->GetColumnIds();
  vector<idx_t> projection_ids;
  projection_ids.reserve(get->projection_ids.size());
  for (auto& projection_id : get->projection_ids) {
    projection_ids.push_back(projection_id.GetIndex());
  }

  TableFunctionInitInput const init_input(get->bind_data.get(), std::move(column_indexes),
                                          projection_ids, &get->table_filters);
  auto table_filters = BuildLanceTableFilterIRParts(names, types, init_input, false);
  parts = std::move(table_filters.parts);

  vector<const Expression*> predicates;
  if (!TryCollectDeleteFilterPredicates(*child, predicates, out_error)) {
    return false;
  }

  parts.reserve(parts.size() + predicates.size());
  for (const auto* predicate : predicates) {
    if (predicate == nullptr) {
      out_error = "unsupported DELETE plan: null predicate expression";
      return false;
    }

    string part;
    if (!TryBuildLanceExprFilterIR(*get, names, types, false, *predicate, part)) {
      out_error = "unsupported DELETE predicate for Lance: " + predicate->ToString();
      return false;
    }

    parts.push_back(std::move(part));
  }

  if (!TryEncodeLanceFilterIRMessage(parts, out_filter_ir)) {
    out_error = "failed to encode Lance filter IR for DELETE";
    return false;
  }

  return true;
}

}
struct LanceDeleteSourceState : public GlobalSourceState {
  bool emitted = false;
};

class LanceDeleteByRowIdsGlobalState : public GlobalSinkState {
public:
  LanceDeleteByRowIdsGlobalState() = default;

  ~LanceDeleteByRowIdsGlobalState() override {
    if (row_id_handle != nullptr) {
      lance_merge_abort(row_id_handle);
      row_id_handle = nullptr;
    }
  }

  LanceDeleteByRowIdsGlobalState(const LanceDeleteByRowIdsGlobalState&) = delete;
  LanceDeleteByRowIdsGlobalState& operator=(const LanceDeleteByRowIdsGlobalState&) = delete;
  LanceDeleteByRowIdsGlobalState(LanceDeleteByRowIdsGlobalState&&) = delete;
  LanceDeleteByRowIdsGlobalState& operator=(LanceDeleteByRowIdsGlobalState&&) = delete;

  void EnsureHandle(ClientContext& client, const LanceTableEntry& table);

public:
  mutex lock;
  string open_path;
  vector<string> option_keys;
  vector<string> option_values;
  void* row_id_handle = nullptr;
  uint64_t deleted_rows = 0;
};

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

struct LanceDeleteByRowIdsLocalState : public LocalSinkState {};

struct LanceDeleteByRowIdsSourceState : public GlobalSourceState {
  bool emitted = false;
};

class PhysicalLanceDeleteByRowIds final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceDeleteByRowIds(PhysicalPlan& physical_plan, idx_t row_id_index_p,
                              vector<LogicalType> types_p, LanceTableEntry& table_p,
                              idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        row_id_index(row_id_index_p) {}

  [[nodiscard]] bool IsSink() const override {
    return true;
  }
  [[nodiscard]] bool IsSource() const override {
    return true;
  }
  [[nodiscard]] bool ParallelSink() const override {
    return true;
  }

  unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext& context) const override {
    LanceAuthorizeTableWrite(context, table, duckdb::hyleon::auth::DeletePrivilege(context),
                             "DELETE");
    return make_uniq<LanceDeleteByRowIdsGlobalState>();
  }

  unique_ptr<LocalSinkState> GetLocalSinkState(
      [[maybe_unused]] ExecutionContext& context) const override {
    return make_uniq<LanceDeleteByRowIdsLocalState>();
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
    return make_uniq<LanceDeleteByRowIdsSourceState>();
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override;

  [[nodiscard]] string GetName() const override {
    return "LanceDeleteByRowIds";
  }

private:
  LanceTableEntry& table;
  idx_t row_id_index;
};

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

namespace {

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

}
class PhysicalLanceDelete final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceDelete(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                      LanceTableEntry& table_p, string filter_ir_p, idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        filter_ir(std::move(filter_ir_p)) {}

  [[nodiscard]] bool IsSource() const override {
    return true;
  }

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<LanceDeleteSourceState>();
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<LanceDeleteSourceState>();
    if (state.emitted) {
      return SourceResultType::FINISHED;
    }

    state.emitted = true;

    LanceAuthorizeTableWrite(context.client, table,
                             duckdb::hyleon::auth::DeletePrivilege(context.client), "DELETE");

    LanceReserveAppendOnlyMemWalBase(context.client, table);

    const LanceResolvedStorageOptions resolved =
        LanceResolvedStorageOptions::ForTable(context.client, table);
    string open_path = resolved.OpenPath();
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();

    LanceStorageOptionPointers option_pointers(option_keys, option_values);

    void* txn = nullptr;
    int64_t deleted_rows = 0;
    const auto* filter_ptr = filter_ir.empty() ? nullptr : const_data_ptr_cast(filter_ir.data());
    auto rc = lance_delete_transaction_with_storage_options(
        open_path.c_str(), option_pointers.Keys(), option_pointers.Values(),
        option_pointers.Count(), filter_ptr, filter_ir.size(),
        LanceGetSessionHandle(context.client), &txn, &deleted_rows);
    string deleted_context;
    if (deleted_rows != 0) {
      deleted_context = StringUtil::Format(" (%lld rows deleted)", deleted_rows);
    }

    auto outcome = FinishLanceAppend(rc, txn, open_path, "DELETE", deleted_context);
    LanceThrowIfOptimisticConflict(outcome.error);
    if (!outcome.error.empty()) {
      throw IOException(outcome.error);
    }
    CommitOrRegisterLanceAppend(context.client, table, std::move(open_path), std::move(option_keys),
                                std::move(option_values), outcome, "modify_existing");

    LanceEmitRowCount(chunk, deleted_rows);
    return SourceResultType::FINISHED;
  }

  [[nodiscard]] string GetName() const override {
    return "LanceDelete";
  }

private:
  LanceTableEntry& table;
  string filter_ir;
};

PhysicalOperator& PlanLanceDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalDelete& op, PhysicalOperator* prebuilt_child) {
  if (op.return_chunk) {
    throw NotImplementedException("Lance DELETE does not support RETURNING yet");
  }

  auto* lance_table = &RequireLanceTableEntry(op.table, "PlanLanceDelete");

  string filter_ir;
  string error;
  if (!TryBuildLanceDeleteFilterIR(op, filter_ir, error)) {
    if (auto* fallback = PlanLanceDeleteByRowIds(planner, op, *lance_table, prebuilt_child)) {
      return *fallback;
    }

    if (error.empty()) {
      error = "unsupported DELETE plan";
    }

    throw NotImplementedException(error);
  }

  auto& del = planner.Make<PhysicalLanceDelete>(op.types, *lance_table, std::move(filter_ir),
                                                op.estimated_cardinality);
  (void)context;
  return del;
}

}
