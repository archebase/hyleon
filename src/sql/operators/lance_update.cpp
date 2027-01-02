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

#include "hyleon/sql/optimizer/lance_expr_ir.hpp"
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/scan/lance_scan_bind_data.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/update.hpp"

#include <utility>

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::sql;

#include "hyleon/sql/operators/lance_update.hpp"
#include "hyleon/sql/optimizer/lance_scan_schema.hpp"

namespace hyleon::storage {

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

}  // namespace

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

}  // namespace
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
    EncodeLanceExprIR(*parts.get, LanceScanSchema{scan_bind->names, scan_bind->types},
                      set_expr_scope, *set_expr, expr_ir);
    set_expr_irs.push_back(std::move(expr_ir));
  }

  return planner.Make<PhysicalLanceUpdateOverwrite>(op.types, *lance_table, std::move(predicate_ir),
                                                    std::move(set_columns), std::move(set_expr_irs),
                                                    op.estimated_cardinality);
}

}  // namespace hyleon::storage
