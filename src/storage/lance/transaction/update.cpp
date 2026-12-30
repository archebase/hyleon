#include "duckdb.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/update.hpp"

#include <cstddef>
#include <cstdint>
#include <utility>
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

struct LanceUpdatePlanParts {
  LogicalProjection* projection = nullptr;
  LogicalGet* get = nullptr;
  vector<LogicalFilter*> filters;
};

namespace {

LanceUpdatePlanParts ExtractUpdatePlanParts(LogicalUpdate& op) {
  LanceUpdatePlanParts parts;
  LogicalOperator& child = LanceSingleChildOperator(op, "Lance UPDATE expects a child plan");

  parts.projection = dynamic_cast<LogicalProjection*>(&child);
  if (parts.projection == nullptr) {
    throw NotImplementedException("Lance UPDATE only supports the standard UPDATE planning path");
  }

  LogicalOperator* node =
      &LanceSingleChildOperator(*parts.projection, "Lance UPDATE projection has no child");
  while (true) {
    if (node->type == LogicalOperatorType::LOGICAL_PROJECTION) {
      auto& proj = node->Cast<LogicalProjection>();
      node = &LanceSingleChildOperator(proj, "Lance UPDATE projection has no child");
      continue;
    }
    if (node->type == LogicalOperatorType::LOGICAL_FILTER) {
      auto& filter = node->Cast<LogicalFilter>();
      parts.filters.push_back(&filter);
      node = &LanceSingleChildOperator(filter, "Lance UPDATE filter has no child");
      continue;
    }
    break;
  }

  parts.get = dynamic_cast<LogicalGet*>(node);
  if (parts.get == nullptr) {
    throw NotImplementedException("Lance UPDATE does not support UPDATE with joins or FROM");
  }

  return parts;
}

void AppendLanceUpdateFilterParts(ClientContext& context, const LogicalGet& get,
                                  const LanceScanBindData& scan_bind,
                                  const vector<LogicalFilter*>& filters,
                                  vector<string>& predicate_ir_parts) {
  for (auto* filter : filters) {
    if (filter == nullptr) {
      continue;
    }
    LanceSingleChildOperator(*filter, "Lance UPDATE filter has no child");
    for (auto& expr : filter->expressions) {
      if (!expr) {
        continue;
      }
      if (expr->IsFoldable()) {
        Value folded;
        if (ExpressionExecutor::TryEvaluateScalar(context, *expr, folded) &&
            folded.type() == LogicalTypeId::BOOLEAN && !folded.IsNull() &&
            folded.GetValue<bool>()) {
          continue;
        }
      }
      string expr_ir;
      if (!TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr,
                                     expr_ir)) {
        throw NotImplementedException("Lance UPDATE does not support WHERE expression: %s",
                                      expr->ToString());
      }
      predicate_ir_parts.push_back(std::move(expr_ir));
    }
  }
}

}
class PhysicalLanceUpdateOverwrite final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceUpdateOverwrite(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                               LanceTableEntry& table_p, string predicate_ir_p,
                               vector<string> set_columns_p, vector<string> set_expr_irs_p,
                               idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        predicate_ir(std::move(predicate_ir_p)),
        set_columns(std::move(set_columns_p)),
        set_expr_irs(std::move(set_expr_irs_p)) {}

  [[nodiscard]] bool IsSource() const override {
    return true;
  }

  class UpdateSourceState : public GlobalSourceState {
  public:
    bool emitted = false;
    uint64_t rows_updated = 0;
  };

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<UpdateSourceState>();
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<UpdateSourceState>();
    if (state.emitted) {
      return SourceResultType::FINISHED;
    }
    state.emitted = true;

    LanceAuthorizeTableWrite(context.client, table, "UPDATE", "UPDATE");

    if (set_columns.size() != set_expr_irs.size()) {
      throw InternalException("Lance UPDATE has mismatched SET columns/values");
    }

    LanceReserveAppendOnlyMemWalBase(context.client, table);

    const LanceResolvedStorageOptions resolved =
        LanceResolvedStorageOptions::ForTable(context.client, table);
    string open_path = resolved.OpenPath();
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();

    LanceStorageOptionPointers option_pointers(option_keys, option_values);

    vector<const char*> set_col_ptrs = LanceStringPointerArray(set_columns);
    vector<const uint8_t*> set_expr_ir_ptrs;
    vector<size_t> set_expr_ir_lens;
    set_expr_ir_ptrs.reserve(set_expr_irs.size());
    set_expr_ir_lens.reserve(set_expr_irs.size());
    for (const auto& set_expr_ir : set_expr_irs) {
      set_expr_ir_ptrs.push_back(const_data_ptr_cast(set_expr_ir.data()));
      set_expr_ir_lens.push_back(set_expr_ir.size());
    }

    void* txn = nullptr;
    uint64_t rows_updated = 0;
    const auto* predicate_ptr =
        predicate_ir.empty() ? nullptr : const_data_ptr_cast(predicate_ir.data());
    auto rc = lance_overwrite_update_transaction_with_irs_and_storage_options(
        open_path.c_str(), option_pointers.Keys(), option_pointers.Values(),
        option_pointers.Count(), predicate_ptr, predicate_ir.size(), set_col_ptrs.data(),
        set_expr_ir_ptrs.data(), set_expr_ir_lens.data(), set_columns.size(),
        kLanceDefaultMaxRowsPerFile, kLanceDefaultMaxRowsPerGroup, kLanceDefaultMaxBytesPerFile,
        LanceGetSessionHandle(context.client), &txn, &rows_updated);
    string updated_context;
    if (rows_updated != 0) {
      updated_context = StringUtil::Format(" (%llu rows updated)", rows_updated);
    }
    auto outcome = FinishLanceAppend(rc, txn, open_path, "UPDATE", updated_context);
    if (!outcome.error.empty()) {
      LanceThrowIfOptimisticConflict(outcome.error);
      throw IOException(outcome.error);
    }
    CommitOrRegisterLanceAppend(context.client, table, std::move(open_path), std::move(option_keys),
                                std::move(option_values), outcome, "modify_existing");

    state.rows_updated = rows_updated;

    LanceEmitRowCount(chunk, NumericCast<int64_t>(state.rows_updated));
    return SourceResultType::FINISHED;
  }

  [[nodiscard]] string GetName() const override {
    return "LanceUpdateOverwrite";
  }

  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override {
    InsertionOrderPreservingMap<string> result;
    result["Predicate IR Bytes"] = predicate_ir.empty() ? "0" : to_string(predicate_ir.size());
    result["SET Columns"] = StringUtil::Join(set_columns, "\n");
    result["SET Expr IR Count"] = to_string(set_expr_irs.size());
    return result;
  }

private:
  LanceTableEntry& table;
  string predicate_ir;
  vector<string> set_columns;
  vector<string> set_expr_irs;
};

namespace {

string BuildLanceUpdatePredicateIR(ClientContext& context, LanceUpdatePlanParts& parts,
                                   LanceScanBindData& scan_bind) {
  vector<string> predicate_ir_parts;
  if (parts.get->table_filters.HasFilters()) {
    LanceFilterIRBuildResult pushed_filters;
    TryBuildLanceTableFilterIRParts(parts.get->GetColumnIds(), scan_bind.names, scan_bind.types,
                                    parts.get->table_filters, false, pushed_filters);
    if (!pushed_filters.all_filters_pushed) {
      throw NotImplementedException(
          "Lance UPDATE does not support one or more pushed table filters");
    }
    predicate_ir_parts = std::move(pushed_filters.parts);
  }

  for (auto& part : scan_bind.lance_pushed_filter_ir_parts) {
    if (!part.empty()) {
      predicate_ir_parts.push_back(part);
    }
  }

  AppendLanceUpdateFilterParts(context, *parts.get, scan_bind, parts.filters, predicate_ir_parts);

  string predicate_ir;
  if (!TryEncodeLanceFilterIRMessage(predicate_ir_parts, predicate_ir)) {
    throw InternalException("Failed to encode Lance UPDATE predicate IR");
  }
  return predicate_ir;
}

}
PhysicalOperator& PlanLanceUpdateOverwrite(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalUpdate& op) {
  if (op.return_chunk) {
    throw NotImplementedException("Lance UPDATE does not support RETURNING");
  }

  auto* lance_table = &RequireLanceTableEntry(op.table, "PlanLanceUpdateOverwrite");
  RefuseCoercedColumnWrite(*lance_table, "UPDATE on");

  auto parts = ExtractUpdatePlanParts(op);
  auto* scan_bind = (parts.get != nullptr) && parts.get->bind_data
                        ? dynamic_cast<LanceScanBindData*>(parts.get->bind_data.get())
                        : nullptr;
  if (scan_bind == nullptr) {
    throw InternalException("Lance UPDATE is missing Lance scan bind data");
  }

  auto predicate_ir = BuildLanceUpdatePredicateIR(context, parts, *scan_bind);

  vector<string> set_columns;
  vector<string> set_expr_irs;
  set_columns.reserve(op.columns.size());
  set_expr_irs.reserve(op.columns.size());

  if (parts.projection == nullptr) {
    throw InternalException("Lance UPDATE is missing projection");
  }

  auto& set_expr_scope =
      LanceSingleChildOperator(*parts.projection, "Lance UPDATE projection has no child");

  for (idx_t i = 0; i < op.columns.size(); i++) {
    const auto& target_col = op.table.GetColumns().GetColumn(op.columns[i]);
    set_columns.push_back(target_col.Name().GetIdentifierName());

    if (!op.expressions[i]) {
      throw InternalException("Lance UPDATE has null SET expression");
    }

    unique_ptr<Expression> set_expr;
    if (op.expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_REF) {
      auto& ref = op.expressions[i]->Cast<BoundReferenceExpression>();
      auto idx = ref.Index();
      if (idx >= parts.projection->expressions.size()) {
        throw InternalException("Lance UPDATE SET expression has invalid projection index");
      }
      set_expr = parts.projection->expressions[idx]->Copy();
    } else if (op.expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
      auto& ref = op.expressions[i]->Cast<BoundColumnRefExpression>();
      if (ref.Binding().table_index != parts.projection->table_index) {
        throw NotImplementedException("Lance UPDATE does not support UPDATE with joins or FROM");
      }
      if (ref.Binding().column_index >= parts.projection->expressions.size()) {
        throw InternalException("Lance UPDATE SET expression has invalid projection index");
      }
      set_expr = parts.projection->expressions[ref.Binding().column_index]->Copy();
    } else {
      set_expr = op.expressions[i]->Copy();
    }
    string expr_ir;
    EncodeLanceExprIR(*parts.get, *scan_bind, set_expr_scope, *set_expr, expr_ir);
    set_expr_irs.push_back(std::move(expr_ir));
  }

  return planner.Make<PhysicalLanceUpdateOverwrite>(op.types, *lance_table, std::move(predicate_ir),
                                                    std::move(set_columns), std::move(set_expr_irs),
                                                    op.estimated_cardinality);
}

}
