#include "lance_exec_ir.hpp"

#include "lance_expr_ir.hpp"
#include "lance_filter_ir.hpp"
#include "lance_probe_guard.hpp"
#include "lance_pushdown_guard.hpp"
#include "lance_scan_bind_data.hpp"
#include "little_endian.hpp"
#include "pgwire/ascii_case.hpp"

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

namespace duckdb {

namespace {

bool TryWriteU32Count(string& out, idx_t count) {
  if (count > NumericCast<idx_t>(NumericLimits<uint32_t>::Maximum())) {
    return false;
  }
  WriteU32(out, NumericCast<uint32_t>(count));
  return true;
}

}

enum class ExecIrAggFunc : uint8_t {
  SUM = 1,
  COUNT = 2,
  COUNT_STAR = 3,
  MIN = 4,
  MAX = 5,
  AVG = 6,
};

enum class ExecIrExprTag : uint8_t {
  COLUMN_REF = 1,
  LITERAL = 2,
  BINARY = 3,
  CAST = 4,
};

enum class ExecIrLiteralTag : uint8_t {
  NULL_ = 0,
  INT64 = 1,
  DOUBLE = 2,
  BOOL = 3,
  STRING = 4,
  DECIMAL128 = 5,
};

enum class ExecIrOutputTypeTag : uint8_t {
  BOOL = 1,
  INT64 = 2,
  DOUBLE = 3,
  DATE = 4,
  TIMESTAMP_US = 5,
  VARCHAR = 6,
  DECIMAL = 7,
};

namespace {

bool TryEncodeOutputTypeHint(const LogicalType& type, string& out) {
  out.clear();
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::BOOL));
      return true;
    case LogicalTypeId::BIGINT:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::INT64));
      return true;
    case LogicalTypeId::DOUBLE:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::DOUBLE));
      return true;
    case LogicalTypeId::DATE:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::DATE));
      return true;
    case LogicalTypeId::TIMESTAMP:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::TIMESTAMP_US));
      return true;
    case LogicalTypeId::VARCHAR:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::VARCHAR));
      return true;
    case LogicalTypeId::DECIMAL: {
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::DECIMAL));
      WriteU8(out, DecimalType::GetWidth(type));
      WriteU8(out, DecimalType::GetScale(type));
      return true;
    }
    default:
      return false;
  }
}

bool TryMapAggName(const Identifier& raw_name, const vector<unique_ptr<Expression>>& children,
                   bool aggregate, ExecIrAggFunc& out) {
  auto name = hyleon::pgwire::FoldAscii(raw_name.GetIdentifierName());
  if (name == "sum") {
    out = ExecIrAggFunc::SUM;
    return true;
  }
  if (aggregate && name == "count_star") {
    out = ExecIrAggFunc::COUNT_STAR;
    return true;
  }
  if (name == "count") {
    out = children.empty() ? ExecIrAggFunc::COUNT_STAR : ExecIrAggFunc::COUNT;
    return true;
  }
  if (name == "min") {
    out = ExecIrAggFunc::MIN;
    return true;
  }
  if (name == "max") {
    out = ExecIrAggFunc::MAX;
    return true;
  }
  if (name == "avg" || name == "average") {
    out = ExecIrAggFunc::AVG;
    return true;
  }
  return false;
}

bool TryEncodeLiteral(const Value& v, string& out) {
  WriteU8(out, static_cast<uint8_t>(ExecIrExprTag::LITERAL));
  if (v.IsNull()) {
    WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::NULL_));
    return true;
  }
  switch (v.type().id()) {
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UTINYINT: {
      auto i64 = v.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::INT64));
      WriteI64(out, i64);
      return true;
    }
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::FLOAT: {
      auto f64 = v.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::DOUBLE));
      WriteF64(out, f64);
      return true;
    }
    case LogicalTypeId::BOOLEAN: {
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::BOOL));
      WriteU8(out, v.GetValue<bool>() ? 1 : 0);
      return true;
    }
    case LogicalTypeId::VARCHAR: {
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::STRING));
      WriteLenPrefixedBytes(out, v.GetValue<string>());
      return true;
    }
    case LogicalTypeId::DECIMAL: {
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::DECIMAL128));
      WriteU8(out, DecimalType::GetWidth(v.type()));
      WriteU8(out, DecimalType::GetScale(v.type()));
      hugeint_t dec{};
      switch (v.type().InternalType()) {
        case PhysicalType::INT16:
          dec = Hugeint::Convert(v.GetValueUnsafe<int16_t>());
          break;
        case PhysicalType::INT32:
          dec = Hugeint::Convert(v.GetValueUnsafe<int32_t>());
          break;
        case PhysicalType::INT64:
          dec = Hugeint::Convert(v.GetValueUnsafe<int64_t>());
          break;
        case PhysicalType::INT128:
          dec = v.GetValueUnsafe<hugeint_t>();
          break;
        default:
          return false;
      }
      WriteI128(out, dec);
      return true;
    }
    default:
      return false;
  }
}

struct ExecIrExprSink {
  string* out;
  unordered_set<idx_t>* out_col_idxs;
};

struct ExecIrExprScope {
  const LogicalGet* scan_get;
  const LanceScanBindData* scan_bind;
  const vector<const vector<unique_ptr<Expression>>*>* projection_stack;
  idx_t projection_stack_offset;
};

bool TryEncodeExecExpr(const ExecIrExprScope& scope, const Expression& expr, int64_t depth,
                       const ExecIrExprSink& sink);

bool TryEncodeBinaryExpr(const ExecIrExprScope& scope,
                         const vector<unique_ptr<Expression>>& children, const string& op_name,
                         int64_t depth, const ExecIrExprSink& sink) {
  if (children.size() != 2 || !children[0] || !children[1]) {
    return false;
  }
  uint8_t bop = 0;
  if (!TryEncodeLanceExprIRBinaryOp(op_name, bop)) {
    return false;
  }
  WriteU8(*sink.out, static_cast<uint8_t>(ExecIrExprTag::BINARY));
  WriteU8(*sink.out, bop);

  const LogicalType* decimal_type = nullptr;
  if (children[0]->GetReturnType().id() == LogicalTypeId::DECIMAL) {
    decimal_type = &children[0]->GetReturnType();
  } else if (children[1]->GetReturnType().id() == LogicalTypeId::DECIMAL) {
    decimal_type = &children[1]->GetReturnType();
  }

  for (const auto& child_expr : children) {
    if (decimal_type != nullptr &&
        child_expr->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
      Value value;
      if (!LanceTryCastConstant(child_expr->Cast<BoundConstantExpression>().GetValue(),
                                *decimal_type, value)) {
        return false;
      }
      if (!TryEncodeLiteral(value, *sink.out)) {
        return false;
      }
    } else if (!TryEncodeExecExpr(scope, *child_expr, depth + 1, sink)) {
      return false;
    }
  }
  return true;
}

bool TryEncodeExecExpr(const ExecIrExprScope& scope, const Expression& expr, int64_t depth,
                       const ExecIrExprSink& sink) {
  LanceCheckExprIRNestingDepth(depth, "exec IR");
  const auto& scan_get = *scope.scan_get;
  const auto& scan_bind = *scope.scan_bind;
  auto& out = *sink.out;
  auto& out_col_idxs = *sink.out_col_idxs;
  const auto& projection_stack = *scope.projection_stack;
  const auto* projection_exprs = scope.projection_stack_offset < projection_stack.size()
                                     ? projection_stack[scope.projection_stack_offset]
                                     : nullptr;

  auto encode_column = [&](const ColumnIndex& col_index) -> bool {
    if (col_index.IsVirtualColumn()) {
      return false;
    }
    auto col_id = col_index.GetPrimaryIndex();
    if (col_id >= scan_bind.names.size() || scan_bind.names[col_id].empty()) {
      return false;
    }
    out_col_idxs.emplace(col_id);
    WriteU8(out, static_cast<uint8_t>(ExecIrExprTag::COLUMN_REF));
    WriteLenPrefixedBytes(out, scan_bind.names[col_id]);
    return true;
  };

  auto cls = expr.GetExpressionClass();
  if (cls == ExpressionClass::BOUND_COLUMN_REF) {
    const auto& colref = expr.Cast<BoundColumnRefExpression>();
    if (colref.Binding().table_index != scan_get.table_index) {
      auto col_idx = colref.Binding().column_index.GetIndex();
      if (projection_exprs == nullptr || col_idx >= projection_exprs->size() ||
          !(*projection_exprs)[col_idx]) {
        return false;
      }
      return TryEncodeExecExpr(
          {&scan_get, &scan_bind, scope.projection_stack, scope.projection_stack_offset + 1},
          *(*projection_exprs)[col_idx], depth + 1, sink);
    }
    const auto& column_ids = scan_get.GetColumnIds();
    auto col_idx = colref.Binding().column_index.GetIndex();
    return col_idx < column_ids.size() && encode_column(column_ids[col_idx]);
  }
  if (cls == ExpressionClass::BOUND_REF) {
    const auto& ref = expr.Cast<BoundReferenceExpression>();
    auto ref_idx = ref.Index();
    if (projection_exprs != nullptr && ref_idx < projection_exprs->size() &&
        (*projection_exprs)[ref_idx] && (*projection_exprs)[ref_idx].get() != &expr) {
      return TryEncodeExecExpr(
          {&scan_get, &scan_bind, scope.projection_stack, scope.projection_stack_offset + 1},
          *(*projection_exprs)[ref_idx], depth + 1, sink);
    }
    const auto& column_ids = scan_get.GetColumnIds();
    return ref_idx < column_ids.size() && encode_column(column_ids[ref_idx]);
  }
  if (cls == ExpressionClass::BOUND_CONSTANT) {
    return TryEncodeLiteral(expr.Cast<BoundConstantExpression>().GetValue(), out);
  }
  if (cls == ExpressionClass::BOUND_FUNCTION) {
    const auto& fn = expr.Cast<BoundFunctionExpression>();
    if (BoundCastExpression::IsCast(expr)) {
      const auto& child = BoundCastExpression::Child(fn);
      if (child.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
        Value value;
        if (!LanceTryCastConstant(child.Cast<BoundConstantExpression>().GetValue(),
                                  fn.GetReturnType(), value)) {
          return false;
        }
        return TryEncodeLiteral(value, out);
      }
      if (BoundCastExpression::IsTryCast(fn)) {
        return false;
      }
      string type_hint;
      if (!TryEncodeOutputTypeHint(fn.GetReturnType(), type_hint)) {
        return false;
      }
      WriteU8(out, static_cast<uint8_t>(ExecIrExprTag::CAST));
      WriteBytes(out, const_data_ptr_cast(type_hint.data()), type_hint.size());
      return TryEncodeExecExpr(scope, child, depth + 1, sink);
    }
    const string op_name = fn.Function().GetName().GetIdentifierName();
    return TryEncodeBinaryExpr(scope, fn.GetChildren(), op_name, depth, sink);
  }
  if (cls == ExpressionClass::BOUND_OPERATOR) {
    const auto& op = expr.Cast<BoundOperatorExpression>();
    const string op_name = ExpressionTypeToOperator(expr.GetExpressionType());
    return TryEncodeBinaryExpr(scope, op.GetChildren(), op_name, depth, sink);
  }
  return false;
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
    if (func == ExecIrAggFunc::COUNT_STAR) {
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
