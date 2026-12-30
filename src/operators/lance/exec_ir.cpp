#include "duckdb/hyleon/operators/lance/exec_ir.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <tuple>
#include <utility>
#include "detail/exec_ir_internal.hpp"
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::operators::lance {

namespace {

bool TryWriteU32Count(string& out, idx_t count) {
  if (count > NumericCast<idx_t>(NumericLimits<uint32_t>::Maximum())) {
    return false;
  }
  WriteU32(out, NumericCast<uint32_t>(count));
  return true;
}

}

namespace {

struct EncodedGroup {
  string output_name;
  string encoded_expr;
  string output_type_hint;
};

struct EncodedAgg {
  ExecIrAggFunc func{};
  string output_name;
  string encoded_args;
  string output_type_hint;
  uint32_t arg_count{};
};

bool TryValidateExecIrAggregate(const LogicalAggregate& aggregate,
                                const LanceScanBindData& scan_bind) {
  if (!aggregate.grouping_functions.empty()) {
    return false;
  }
  if (!aggregate.grouping_sets.empty()) {
    if (aggregate.grouping_sets.size() != 1) {
      return false;
    }
    const auto& set = aggregate.grouping_sets[0];
    if (set.size() != aggregate.groups.size()) {
      return false;
    }
    for (idx_t i = 0; i < aggregate.groups.size(); i++) {
      if (!set.contains(ProjectionIndex(i))) {
        return false;
      }
    }
  }
  if (aggregate.children.size() != 1 || !aggregate.children[0]) {
    return false;
  }
  if (scan_bind.names.size() != scan_bind.types.size()) {
    return false;
  }
  return true;
}

bool TryBuildExecIrGroups(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const vector<const vector<unique_ptr<Expression>>*>& projection_stack,
                          const LogicalAggregate& aggregate, unordered_set<idx_t>& col_idxs,
                          vector<EncodedGroup>& groups) {
  std::function<bool(const Expression&)> is_supported_group_expr;
  is_supported_group_expr = [&](const Expression& expr) -> bool {
    if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ||
        expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
      return true;
    }
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
      return false;
    }
    const auto& cast = expr.Cast<BoundFunctionExpression>();
    return is_supported_group_expr(BoundCastExpression::Child(cast));
  };

  groups.reserve(aggregate.groups.size());
  for (const auto& expr : aggregate.groups) {
    auto group_verdict = expr ? CheckLanceExecValuePushdown(*expr, false)
                              : LancePushdownVerdict{false, LancePushdownReject::SHAPE, "group"};
    if (!expr || !group_verdict.pushable) {
      return false;
    }
    if (!is_supported_group_expr(*expr)) {
      return false;
    }
    string expr_buf;
    unordered_set<idx_t> tmp_idxs;
    tmp_idxs.reserve(4);
    if (!TryEncodeExecExpr({&scan_get, &scan_bind, &projection_stack, 0}, *expr, 0,
                           {&expr_buf, &tmp_idxs})) {
      return false;
    }

    EncodedGroup g;
    g.output_name = expr->GetName().GetIdentifierName();
    g.encoded_expr = std::move(expr_buf);
    if (!TryEncodeOutputTypeHint(expr->GetReturnType(), g.output_type_hint)) {
      return false;
    }
    for (auto idx : tmp_idxs) {
      col_idxs.emplace(idx);
    }
    groups.push_back(std::move(g));
  }
  return true;
}

bool TryBuildExecIrScanProjection(const LanceScanBindData& scan_bind,
                                  const unordered_set<idx_t>& col_idxs,
                                  vector<string>& scan_projection) {
  scan_projection.reserve(col_idxs.size());
  vector<idx_t> sorted_idxs;
  sorted_idxs.reserve(col_idxs.size());
  for (auto idx : col_idxs) {
    sorted_idxs.push_back(idx);
  }
  std::sort(sorted_idxs.begin(), sorted_idxs.end());
  for (auto idx : sorted_idxs) {
    if (idx >= scan_bind.names.size()) {
      return false;
    }
    const auto& name = scan_bind.names[idx];
    if (name.empty()) {
      return false;
    }
    scan_projection.push_back(name);
  }
  return true;
}

bool TryApplyExecIrPostProjection(const LogicalProjection* post_projection,
                                  const LogicalAggregate& aggregate, vector<EncodedGroup>& groups,
                                  vector<EncodedAgg>& aggs, vector<string>& output_names) {
  if (post_projection == nullptr) {
    return true;
  }
  if (post_projection->children.size() != 1 || !post_projection->children[0]) {
    return false;
  }
  if (post_projection->expressions.size() != output_names.size()) {
    return false;
  }
  for (idx_t i = 0; i < post_projection->expressions.size(); i++) {
    const auto& expr_ptr = post_projection->expressions[i];
    if (!expr_ptr || expr_ptr->HasParameter() || expr_ptr->IsVolatile() || expr_ptr->CanThrow()) {
      return false;
    }

    const Expression* base = expr_ptr.get();
    while (base->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
           BoundCastExpression::IsCast(*base)) {
      const auto& cast = base->Cast<BoundFunctionExpression>();
      base = &BoundCastExpression::Child(cast);
    }

    idx_t out_idx = DConstants::INVALID_INDEX;
    if (base->GetExpressionClass() == ExpressionClass::BOUND_REF) {
      const auto& ref = base->Cast<BoundReferenceExpression>();
      out_idx = NumericCast<idx_t>(ref.Index());
    } else if (base->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
      const auto& colref = base->Cast<BoundColumnRefExpression>();
      if (colref.Binding().table_index == aggregate.group_index) {
        out_idx = colref.Binding().column_index.GetIndex();
      } else if (colref.Binding().table_index == aggregate.aggregate_index) {
        out_idx = groups.size() + colref.Binding().column_index.GetIndex();
      }
    }
    if (out_idx == DConstants::INVALID_INDEX || out_idx != i || out_idx >= output_names.size()) {
      return false;
    }

    auto name = expr_ptr->GetName().GetIdentifierName();
    if (name.empty()) {
      return false;
    }
    output_names[out_idx] = name;
    if (out_idx < groups.size()) {
      groups[out_idx].output_name = name;
    } else {
      aggs[out_idx - groups.size()].output_name = name;
    }
  }
  return true;
}

bool TryBuildExecIrOrderBy(const LogicalOrder* order, const LogicalAggregate& aggregate,
                           const LogicalProjection* post_projection,
                           const vector<EncodedGroup>& groups, const vector<EncodedAgg>& aggs,
                           const vector<string>& output_names,
                           vector<std::tuple<string, bool, bool>>& order_by) {
  if (order == nullptr) {
    return true;
  }
  order_by.reserve(order->orders.size());
  for (const auto& node : order->orders) {
    if (!node.expression || node.expression->HasParameter() || node.expression->IsVolatile() ||
        node.expression->CanThrow()) {
      return false;
    }

    string name;
    if (node.expression->GetExpressionClass() == ExpressionClass::BOUND_REF) {
      auto& ref = node.expression->Cast<BoundReferenceExpression>();
      auto idx = NumericCast<idx_t>(ref.Index());
      if (idx >= output_names.size()) {
        return false;
      }
      name = output_names[idx];
    } else if (node.expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
      auto& colref = node.expression->Cast<BoundColumnRefExpression>();
      if (colref.Binding().table_index == aggregate.group_index) {
        if (colref.Binding().column_index >= groups.size()) {
          return false;
        }
        name = groups[colref.Binding().column_index].output_name;
      } else if (colref.Binding().table_index == aggregate.aggregate_index) {
        if (colref.Binding().column_index >= aggs.size()) {
          return false;
        }
        name = aggs[colref.Binding().column_index].output_name;
      } else if (post_projection != nullptr &&
                 colref.Binding().table_index == post_projection->table_index) {
        auto idx = colref.Binding().column_index.GetIndex();
        if (idx >= output_names.size()) {
          return false;
        }
        name = output_names[idx];
      } else {
        return false;
      }
    } else {
      return false;
    }

    bool const asc = node.type == OrderType::ASCENDING;
    bool const nulls_first = node.null_order == OrderByNullType::NULLS_FIRST;
    order_by.emplace_back(std::move(name), asc, nulls_first);
  }
  return true;
}

}

namespace {

bool TryBuildExecIrAggs(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                        const vector<const vector<unique_ptr<Expression>>*>& projection_stack,
                        const LogicalAggregate& aggregate, unordered_set<idx_t>& col_idxs,
                        vector<EncodedAgg>& aggs) {
  aggs.reserve(aggregate.expressions.size());

  for (const auto& expr : aggregate.expressions) {
    if (!expr) {
      return false;
    }
    ExecIrAggFunc func{};
    const Expression* arg_expr = nullptr;
    bool count_star = false;

    const Identifier* agg_name = nullptr;
    const vector<unique_ptr<Expression>>* agg_children = nullptr;
    const bool aggregate = expr->GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE;
    if (aggregate) {
      auto& agg = expr->Cast<BoundAggregateExpression>();
      if (agg.IsDistinct() || agg.GetFilter() || agg.GetOrderBys()) {
        return false;
      }
      agg_children = &agg.GetChildren();
      agg_name = &agg.Function().GetName();
    } else if (expr->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
      auto& fn = expr->Cast<BoundFunctionExpression>();
      agg_children = &fn.GetChildren();
      agg_name = &fn.Function().GetName();
    } else {
      return false;
    }
    if (!TryMapAggName(*agg_name, *agg_children, aggregate, func)) {
      return false;
    }
    if (func == ExecIrAggFunc::CountStar) {
      if (!agg_children->empty()) {
        return false;
      }
      count_star = true;
    } else {
      if (agg_children->size() != 1) {
        return false;
      }
      arg_expr = (*agg_children)[0].get();
    }

    EncodedAgg enc;
    enc.func = func;
    enc.output_name = expr->GetName().GetIdentifierName();
    if (!TryEncodeOutputTypeHint(expr->GetReturnType(), enc.output_type_hint)) {
      return false;
    }

    string args_buf;
    uint32_t arg_count = 0;
    unordered_set<idx_t> tmp_idxs;
    tmp_idxs.reserve(8);
    if (count_star) {
      arg_count = 0;
    } else {
      if (arg_expr == nullptr) {
        return false;
      }
      auto argument_verdict = CheckLanceExecValuePushdown(*arg_expr, true);
      if (!argument_verdict.pushable) {
        return false;
      }
      if (!TryEncodeExecExpr({&scan_get, &scan_bind, &projection_stack, 0}, *arg_expr, 0,
                             {&args_buf, &tmp_idxs})) {
        return false;
      }
      for (auto idx : tmp_idxs) {
        col_idxs.emplace(idx);
      }
      arg_count = 1;
    }

    enc.encoded_args = std::move(args_buf);
    enc.arg_count = arg_count;
    aggs.push_back(std::move(enc));
  }
  return true;
}

bool TryWriteExecIrMessage(const string& filter_ir_msg, const vector<string>& scan_projection,
                           const vector<EncodedGroup>& groups, const vector<EncodedAgg>& aggs,
                           string& out_exec_ir) {
  out_exec_ir.clear();
  out_exec_ir.reserve(64 + filter_ir_msg.size() + scan_projection.size() * 16 + groups.size() * 16 +
                      aggs.size() * 32);

  WriteBytes(out_exec_ir, const_data_ptr_cast("LEX1"), 4);
  WriteU32(out_exec_ir, 4);
  WriteU32(out_exec_ir, 0);

  if (!TryWriteU32Count(out_exec_ir, NumericCast<idx_t>(filter_ir_msg.size()))) {
    return false;
  }
  WriteBytes(out_exec_ir, const_data_ptr_cast(filter_ir_msg.data()),
             NumericCast<idx_t>(filter_ir_msg.size()));

  if (!TryWriteU32Count(out_exec_ir, NumericCast<idx_t>(scan_projection.size()))) {
    return false;
  }
  for (const auto& name : scan_projection) {
    WriteLenPrefixedBytes(out_exec_ir, name);
  }

  if (!TryWriteU32Count(out_exec_ir, NumericCast<idx_t>(groups.size()))) {
    return false;
  }
  for (const auto& g : groups) {
    WriteLenPrefixedBytes(out_exec_ir, g.output_name);
    if (!g.encoded_expr.empty()) {
      WriteBytes(out_exec_ir, const_data_ptr_cast(g.encoded_expr.data()),
                 NumericCast<idx_t>(g.encoded_expr.size()));
    }
    if (!g.output_type_hint.empty()) {
      WriteBytes(out_exec_ir, const_data_ptr_cast(g.output_type_hint.data()),
                 NumericCast<idx_t>(g.output_type_hint.size()));
    }
  }

  if (!TryWriteU32Count(out_exec_ir, NumericCast<idx_t>(aggs.size()))) {
    return false;
  }
  for (const auto& agg : aggs) {
    WriteU8(out_exec_ir, static_cast<uint8_t>(agg.func));
    WriteLenPrefixedBytes(out_exec_ir, agg.output_name);
    WriteU32(out_exec_ir, agg.arg_count);
    if (!agg.encoded_args.empty()) {
      WriteBytes(out_exec_ir, const_data_ptr_cast(agg.encoded_args.data()),
                 NumericCast<idx_t>(agg.encoded_args.size()));
    }
    if (!agg.output_type_hint.empty()) {
      WriteBytes(out_exec_ir, const_data_ptr_cast(agg.output_type_hint.data()),
                 NumericCast<idx_t>(agg.output_type_hint.size()));
    }
  }
  return true;
}

}

bool TryEncodeLanceExecIRv1(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                            const LanceExecIRFilterInput& filter,
                            const vector<const vector<unique_ptr<Expression>>*>& projection_stack,
                            const LogicalAggregate& aggregate, const LanceExecIRTailPlan& tail,
                            string& out_exec_ir) {
  if (!TryValidateExecIrAggregate(aggregate, scan_bind)) {
    return false;
  }

  unordered_set<idx_t> col_idxs;
  col_idxs.reserve(16);
  for (auto idx : filter.extra_scan_col_ids) {
    col_idxs.emplace(idx);
  }

  vector<EncodedGroup> groups;
  if (!TryBuildExecIrGroups(scan_get, scan_bind, projection_stack, aggregate, col_idxs, groups)) {
    return false;
  }

  vector<EncodedAgg> aggs;
  if (!TryBuildExecIrAggs(scan_get, scan_bind, projection_stack, aggregate, col_idxs, aggs)) {
    return false;
  }

  vector<string> scan_projection;
  if (!TryBuildExecIrScanProjection(scan_bind, col_idxs, scan_projection)) {
    return false;
  }

  if (!TryWriteExecIrMessage(filter.filter_ir_msg, scan_projection, groups, aggs, out_exec_ir)) {
    return false;
  }

  vector<string> output_names;
  output_names.reserve(groups.size() + aggs.size());
  for (auto& g : groups) {
    output_names.push_back(g.output_name);
  }
  for (auto& a : aggs) {
    output_names.push_back(a.output_name);
  }

  if (!TryApplyExecIrPostProjection(tail.post_projection, aggregate, groups, aggs, output_names)) {
    return false;
  }

  vector<std::tuple<string, bool, bool>> order_by;
  if (!TryBuildExecIrOrderBy(tail.order, aggregate, tail.post_projection, groups, aggs,
                             output_names, order_by)) {
    return false;
  }

  if (!TryWriteU32Count(out_exec_ir, NumericCast<idx_t>(order_by.size()))) {
    return false;
  }
  for (auto& entry : order_by) {
    WriteLenPrefixedBytes(out_exec_ir, std::get<0>(entry));
    WriteU8(out_exec_ir, std::get<1>(entry) ? 1 : 0);
    WriteU8(out_exec_ir, std::get<2>(entry) ? 1 : 0);
  }

  return true;
}

}
