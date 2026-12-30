#include "duckdb/hyleon/operators/lance/expr_ir.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir_complex.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <cstdint>
#include <cstring>
#include <utility>
#include "detail/expr_ir_internal.hpp"

namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::operators::lance {

string ResolveBaseColumnName(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                             idx_t column_index) {
  const auto& column_ids = scan_get.GetColumnIds();
  if (column_index >= column_ids.size()) {
    throw InternalException("Lance UPDATE expression references invalid column");
  }
  const auto& col_index = column_ids[column_index];
  if (col_index.IsVirtualColumn()) {
    throw NotImplementedException(
        "Lance UPDATE does not support expressions "
        "referencing virtual columns");
  }
  auto col_id = col_index.GetPrimaryIndex();
  if (col_id >= scan_bind.names.size()) {
    throw InternalException("Lance UPDATE expression column id is out of range");
  }
  const auto& name = scan_bind.names[col_id];
  if (name.empty()) {
    throw NotImplementedException(
        "Lance UPDATE does not support unnamed columns in SET expressions");
  }
  return name;
}

string ResolveBaseOutputColumnName(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                                   idx_t output_index) {
  idx_t column_index = output_index;
  if (!scan_get.projection_ids.empty()) {
    if (output_index >= scan_get.projection_ids.size()) {
      throw InternalException("Lance UPDATE expression references invalid column");
    }
    column_index = scan_get.projection_ids[output_index].GetIndex();
  }
  return ResolveBaseColumnName(scan_get, scan_bind, column_index);
}

const LogicalOperator& GetSingleChildScope(const LogicalOperator& op) {
  return LanceSingleChildOperator(op, "Lance UPDATE scope operator");
}

const Expression& ProjectionExpr(const LogicalProjection& proj, idx_t column_index,
                                 const char* what) {
  if (column_index >= proj.expressions.size()) {
    throw InternalException("Lance UPDATE projection %s is out of range", what);
  }
  const auto& expr = proj.expressions[column_index];
  if (expr == nullptr) {
    throw InternalException("Lance UPDATE projection %s is out of range", what);
  }
  return *expr;
}

void EncodeScopeColumnRef(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const LogicalOperator& expression_scope, idx_t column_index,
                          int64_t depth, string& out) {
  switch (expression_scope.type) {
    case LogicalOperatorType::LOGICAL_FILTER:
      EncodeScopeColumnRef(scan_get, scan_bind, GetSingleChildScope(expression_scope), column_index,
                           depth, out);
      return;
    case LogicalOperatorType::LOGICAL_PROJECTION: {
      const auto& proj = expression_scope.Cast<LogicalProjection>();
      EncodeUpdateExprNode(scan_get, scan_bind, GetSingleChildScope(proj),
                           ProjectionExpr(proj, column_index, "reference"), depth + 1, out);
      return;
    }
    case LogicalOperatorType::LOGICAL_GET:
      EncodeColumnRef(ResolveBaseOutputColumnName(scan_get, scan_bind, column_index), out);
      return;
    default:
      throw NotImplementedException("Lance UPDATE does not support this expression scope operator");
  }
}

void EncodeScopeColumnBinding(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                              const LogicalOperator& expression_scope, const ColumnBinding& binding,
                              int64_t depth, string& out) {
  switch (expression_scope.type) {
    case LogicalOperatorType::LOGICAL_FILTER:
      EncodeScopeColumnBinding(scan_get, scan_bind, GetSingleChildScope(expression_scope), binding,
                               depth, out);
      return;
    case LogicalOperatorType::LOGICAL_PROJECTION: {
      const auto& proj = expression_scope.Cast<LogicalProjection>();
      if (binding.table_index != proj.table_index) {
        throw NotImplementedException(
            "Lance UPDATE does not support cross-scope binding in SET "
            "expressions");
      }
      EncodeUpdateExprNode(scan_get, scan_bind, GetSingleChildScope(proj),
                           ProjectionExpr(proj, binding.column_index, "binding"), depth + 1, out);
      return;
    }
    case LogicalOperatorType::LOGICAL_GET:
      if (binding.table_index != scan_get.table_index) {
        throw NotImplementedException(
            "Lance UPDATE does not support non-scan bindings in SET "
            "expressions");
      }
      EncodeColumnRef(ResolveBaseColumnName(scan_get, scan_bind, binding.column_index), out);
      return;
    default:
      throw NotImplementedException("Lance UPDATE does not support this expression scope operator");
  }
}

vector<string> EncodeChildExpressions(const LogicalGet& scan_get,
                                      const LanceScanBindData& scan_bind,
                                      const LogicalOperator& expression_scope,
                                      const vector<unique_ptr<Expression>>& children, int64_t depth,
                                      const char* message) {
  vector<string> expressions;
  expressions.reserve(children.size());
  for (idx_t i = 0; i < children.size(); i++) {
    string child_ir;
    EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, ChildExpr(children, i, message),
                         depth + 1, child_ir);
    expressions.push_back(std::move(child_ir));
  }
  return expressions;
}

void EncodeUpdateColumnRefNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                               const LogicalOperator& expression_scope,
                               const BoundColumnRefExpression& ref, int64_t depth, string& out) {
  EncodeScopeColumnBinding(scan_get, scan_bind, expression_scope, ref.Binding(), depth, out);
}

void EncodeUpdateReferenceNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                               const LogicalOperator& expression_scope,
                               const BoundReferenceExpression& ref, int64_t depth, string& out) {
  if (ref.HasAlias()) {
    EncodeColumnRef(ref.GetAlias().GetIdentifierName(), out);
    return;
  }
  EncodeScopeColumnRef(scan_get, scan_bind, expression_scope, ref.Index(), depth, out);
}

void EncodeUpdateCastNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const LogicalOperator& expression_scope,
                          const BoundFunctionExpression& fn, int64_t depth, string& out) {
  if (BoundCastExpression::IsTryCast(fn)) {
    throw NotImplementedException("Lance UPDATE does not support TRY_CAST in SET expressions");
  }
  string child_ir;
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, BoundCastExpression::Child(fn),
                       depth + 1, child_ir);
  string type_ir;
  lance_expr_ir::EncodeTypeHint(fn.GetReturnType(), 0, type_ir);
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::CAST));
  out.append(type_ir);
  WriteLenPrefixedBytes(out, child_ir);
}

void EncodeUpdateComparisonNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                                const LogicalOperator& expression_scope,
                                const BoundFunctionExpression& fn, int64_t depth, string& out) {
  string lhs_ir;
  string rhs_ir;
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, BoundComparisonExpression::Left(fn),
                       depth + 1, lhs_ir);
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, BoundComparisonExpression::Right(fn),
                       depth + 1, rhs_ir);
  uint8_t op = 0;
  EncodeComparisonOp(fn.GetExpressionType(), op);
  EncodeComparisonNode(op, lhs_ir, rhs_ir, out);
}

void EncodeUpdateBetweenNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                             const LogicalOperator& expression_scope,
                             const BoundFunctionExpression& fn, int64_t depth, string& out) {
  string input_ir;
  string lower_ir;
  string upper_ir;
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, BoundBetweenExpression::Input(fn),
                       depth + 1, input_ir);
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope,
                       BoundBetweenExpression::LowerBound(fn), depth + 1, lower_ir);
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope,
                       BoundBetweenExpression::UpperBound(fn), depth + 1, upper_ir);
  uint8_t lower_op = 0;
  uint8_t upper_op = 0;
  EncodeComparisonOp(BoundBetweenExpression::LowerComparisonType(fn), lower_op);
  EncodeComparisonOp(BoundBetweenExpression::UpperComparisonType(fn), upper_op);
  string lower_cmp_ir;
  string upper_cmp_ir;
  EncodeComparisonNode(lower_op, input_ir, lower_ir, lower_cmp_ir);
  EncodeComparisonNode(upper_op, input_ir, upper_ir, upper_cmp_ir);
  vector<string> children;
  children.push_back(std::move(lower_cmp_ir));
  children.push_back(std::move(upper_cmp_ir));
  EncodeConjunctionNode(LanceUpdateExprIRConjunctionOp::AND, children, out);
}

void EncodeUpdateBinaryNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                            const LogicalOperator& expression_scope,
                            const BoundFunctionExpression& fn, uint8_t op, int64_t depth,
                            string& out) {
  string lhs_ir;
  string rhs_ir;
  EncodeUpdateExprNode(
      scan_get, scan_bind, expression_scope,
      ChildExpr(fn.GetChildren(), 0, "Lance UPDATE binary expression has null child"), depth + 1,
      lhs_ir);
  EncodeUpdateExprNode(
      scan_get, scan_bind, expression_scope,
      ChildExpr(fn.GetChildren(), 1, "Lance UPDATE binary expression has null child"), depth + 1,
      rhs_ir);
  EncodeBinaryNode(op, lhs_ir, rhs_ir, out);
}

void EncodeUpdateScalarFunctionNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                                    const LogicalOperator& expression_scope,
                                    const BoundFunctionExpression& fn, int64_t depth, string& out) {
  const auto args =
      EncodeChildExpressions(scan_get, scan_bind, expression_scope, fn.GetChildren(), depth,
                             "Lance UPDATE function expression has null child");
  EncodeFunctionNode(fn.Function().GetName().GetIdentifierName(), args, out);
}

void EncodeUpdateFunctionNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                              const LogicalOperator& expression_scope, const Expression& expr,
                              int64_t depth, string& out) {
  const auto& fn = expr.Cast<BoundFunctionExpression>();
  if (BoundCastExpression::IsCast(fn)) {
    EncodeUpdateCastNode(scan_get, scan_bind, expression_scope, fn, depth, out);
    return;
  }
  if (BoundComparisonExpression::IsComparison(fn.GetExpressionType())) {
    EncodeUpdateComparisonNode(scan_get, scan_bind, expression_scope, fn, depth, out);
    return;
  }
  if (fn.GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
    EncodeUpdateBetweenNode(scan_get, scan_bind, expression_scope, fn, depth, out);
    return;
  }
  uint8_t op = 0;
  if (fn.GetChildren().size() == 2 &&
      TryEncodeLanceExprIRBinaryOp(fn.Function().GetName().GetIdentifierName(), op)) {
    EncodeUpdateBinaryNode(scan_get, scan_bind, expression_scope, fn, op, depth, out);
    return;
  }
  EncodeUpdateScalarFunctionNode(scan_get, scan_bind, expression_scope, fn, depth, out);
}

void EncodeUpdateInListNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                            const LogicalOperator& expression_scope, const Expression& expr,
                            const BoundOperatorExpression& op, int64_t depth, string& out) {
  if (op.GetChildren().size() < 2) {
    throw InternalException("Lance UPDATE IN expression is malformed");
  }
  string lhs_ir;
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope,
                       ChildExpr(op.GetChildren(), 0, "Lance UPDATE IN expression is malformed"),
                       depth + 1, lhs_ir);
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::InList));
  WriteU8(out, expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN ? 1 : 0);
  WriteLenPrefixedBytes(out, lhs_ir);
  WriteU32(out, static_cast<uint32_t>(op.GetChildren().size() - 1));
  for (idx_t i = 1; i < op.GetChildren().size(); i++) {
    string item_ir;
    EncodeUpdateExprNode(
        scan_get, scan_bind, expression_scope,
        ChildExpr(op.GetChildren(), i, "Lance UPDATE IN expression has null list element"),
        depth + 1, item_ir);
    WriteLenPrefixedBytes(out, item_ir);
  }
}

void EncodeUpdateOperatorNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                              const LogicalOperator& expression_scope, const Expression& expr,
                              int64_t depth, string& out) {
  const auto& op = expr.Cast<BoundOperatorExpression>();
  if (expr.GetExpressionType() == ExpressionType::OPERATOR_NOT) {
    if (op.GetChildren().size() != 1) {
      throw InternalException("Lance UPDATE NOT expression is malformed");
    }
    string child_ir;
    EncodeUpdateExprNode(scan_get, scan_bind, expression_scope,
                         ChildExpr(op.GetChildren(), 0, "Lance UPDATE NOT expression is malformed"),
                         depth + 1, child_ir);
    EncodeUnaryNode(LanceUpdateExprIRTag::NOT, child_ir, out);
    return;
  }
  if (expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL ||
      expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL) {
    if (op.GetChildren().size() != 1) {
      throw InternalException("Lance UPDATE IS NULL expression is malformed");
    }
    string child_ir;
    EncodeUpdateExprNode(
        scan_get, scan_bind, expression_scope,
        ChildExpr(op.GetChildren(), 0, "Lance UPDATE IS NULL expression is malformed"), depth + 1,
        child_ir);
    const auto tag = expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL
                         ? LanceUpdateExprIRTag::IsNull
                         : LanceUpdateExprIRTag::IsNotNull;
    EncodeUnaryNode(tag, child_ir, out);
    return;
  }
  if (expr.GetExpressionType() == ExpressionType::COMPARE_IN ||
      expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN) {
    EncodeUpdateInListNode(scan_get, scan_bind, expression_scope, expr, op, depth, out);
    return;
  }
  throw NotImplementedException("Lance UPDATE does not support operator %s in SET expressions",
                                ExpressionTypeToString(expr.GetExpressionType()));
}

void EncodeUpdateConjunctionNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                                 const LogicalOperator& expression_scope, const Expression& expr,
                                 int64_t depth, string& out) {
  const auto& conj = expr.Cast<BoundConjunctionExpression>();
  LanceUpdateExprIRConjunctionOp op{};
  if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
    op = LanceUpdateExprIRConjunctionOp::AND;
  } else if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
    op = LanceUpdateExprIRConjunctionOp::OR;
  } else {
    throw NotImplementedException("Lance UPDATE does not support conjunction %s in SET expressions",
                                  ExpressionTypeToString(expr.GetExpressionType()));
  }
  const auto children =
      EncodeChildExpressions(scan_get, scan_bind, expression_scope, conj.GetChildren(), depth,
                             "Lance UPDATE conjunction expression has null child");
  EncodeConjunctionNode(op, children, out);
}

void EncodeUpdateCaseNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const LogicalOperator& expression_scope, const Expression& expr,
                          int64_t depth, string& out) {
  const auto& case_expr = expr.Cast<BoundCaseExpression>();
  vector<std::pair<string, string>> checks;
  checks.reserve(case_expr.CaseChecks().size());
  for (const auto& check : case_expr.CaseChecks()) {
    const auto& when = check.when_expr;
    const auto& then = check.then_expr;
    if (when == nullptr || then == nullptr) {
      throw InternalException("Lance UPDATE CASE expression has null branch");
    }
    string when_ir;
    string then_ir;
    EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, *when, depth + 1, when_ir);
    EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, *then, depth + 1, then_ir);
    checks.emplace_back(std::move(when_ir), std::move(then_ir));
  }
  string else_ir;
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, case_expr.Else(), depth + 1, else_ir);
  EncodeCaseNode(checks, else_ir, out);
}

void EncodeUpdateExprNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const LogicalOperator& expression_scope, const Expression& expr,
                          int64_t depth, string& out) {
  LanceCheckExprIRNestingDepth(depth, "SET");
  switch (expr.GetExpressionClass()) {
    case ExpressionClass::BOUND_COLUMN_REF:
      EncodeUpdateColumnRefNode(scan_get, scan_bind, expression_scope,
                                expr.Cast<BoundColumnRefExpression>(), depth, out);
      break;
    case ExpressionClass::BOUND_REF:
      EncodeUpdateReferenceNode(scan_get, scan_bind, expression_scope,
                                expr.Cast<BoundReferenceExpression>(), depth, out);
      break;
    case ExpressionClass::BOUND_CONSTANT:
      lance_expr_ir::EncodeLiteral(expr.Cast<BoundConstantExpression>().GetValue(), depth, out);
      break;
    case ExpressionClass::BOUND_FUNCTION:
      EncodeUpdateFunctionNode(scan_get, scan_bind, expression_scope, expr, depth, out);
      break;
    case ExpressionClass::BOUND_OPERATOR:
      EncodeUpdateOperatorNode(scan_get, scan_bind, expression_scope, expr, depth, out);
      break;
    case ExpressionClass::BOUND_CONJUNCTION:
      EncodeUpdateConjunctionNode(scan_get, scan_bind, expression_scope, expr, depth, out);
      break;
    case ExpressionClass::BOUND_CASE:
      EncodeUpdateCaseNode(scan_get, scan_bind, expression_scope, expr, depth, out);
      break;
    default:
      throw NotImplementedException(
          "Lance UPDATE does not support expression class %s in SET expressions",
          ExpressionClassToString(expr.GetExpressionClass()));
  }
}

}  // namespace duckdb::hyleon::operators::lance
