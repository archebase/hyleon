#include "hyleon/sql/optimizer/pushdown_guard.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/sql/optimizer/lance_expr_ir.hpp"
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/sql/optimizer/lance_pushdown_probe.hpp"

#include <cstddef>
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace ::hyleon::common;

namespace hyleon::sql {

const char* LancePushdownRejectName(LancePushdownReject reason) {
  switch (reason) {
    case LancePushdownReject::NONE:
      return "pushable";
    case LancePushdownReject::PARAMETER:
      return "parameter";
    case LancePushdownReject::VOLATILE:
      return "volatile";
    case LancePushdownReject::THROWS:
      return "can_throw";
    case LancePushdownReject::CAST:
      return "cast";
    case LancePushdownReject::COLUMN:
      return "column";
    case LancePushdownReject::TYPE:
      return "type";
    case LancePushdownReject::SHAPE:
      return "shape";
    case LancePushdownReject::FUNCTION:
      return "function";
    case LancePushdownReject::OPTIONS:
      return "options";
    case LancePushdownReject::PATTERN:
      return "pattern";
    default:
      return "unknown";
  }
}

string LancePushdownVerdict::ToString() const {
  return shape.empty() ? string(LancePushdownRejectName(reason))
                       : shape + ":" + LancePushdownRejectName(reason);
}

bool LanceTryGetNonNullVarcharConstant(const Expression& expr, string& out_value) {
  const Value* value = nullptr;
  if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
    value = &expr.Cast<BoundConstantExpression>().GetValue();
  } else if (BoundCastExpression::IsCast(expr)) {
    const auto& cast = expr.Cast<BoundFunctionExpression>();
    if (BoundCastExpression::IsTryCast(cast) ||
        BoundCastExpression::Child(cast).GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return false;
    }
    value = &BoundCastExpression::Child(cast).Cast<BoundConstantExpression>().GetValue();
  } else {
    return false;
  }
  if (value->IsNull()) {
    return false;
  }
  Value cast_value;
  if (!LanceTryCastConstant(*value, LogicalType::VARCHAR, cast_value)) {
    return false;
  }
  out_value = cast_value.GetValue<string>();
  return true;
}

bool LanceComparisonIsDistinctFrom(const Expression& expr) {
  if (!BoundComparisonExpression::IsComparison(expr)) {
    return false;
  }
  return expr.GetExpressionType() == ExpressionType::COMPARE_DISTINCT_FROM ||
         expr.GetExpressionType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM;
}

bool LanceDistinctFromIsColumnConstant(const Expression& expr) {
  if (!LanceComparisonIsDistinctFrom(expr)) {
    return false;
  }
  const auto is_constant = [](const Expression& node) -> bool {
    if (node.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
      return true;
    }
    if (BoundCastExpression::IsCast(node)) {
      const auto& cast = node.Cast<BoundFunctionExpression>();
      return !BoundCastExpression::IsTryCast(cast) &&
             BoundCastExpression::Child(cast).GetExpressionClass() ==
                 ExpressionClass::BOUND_CONSTANT;
    }
    return false;
  };
  const auto is_column = [](const Expression& node) -> bool {
    return node.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ||
           node.GetExpressionClass() == ExpressionClass::BOUND_REF;
  };
  const auto& cmp = expr.Cast<BoundFunctionExpression>();
  const auto& left = BoundComparisonExpression::Left(cmp);
  const auto& right = BoundComparisonExpression::Right(cmp);
  return (is_column(left) && is_constant(right)) || (is_column(right) && is_constant(left));
}

bool LanceExecCastIsReproducible(const LogicalType& from, const LogicalType& to) {
  if (from == to) {
    return true;
  }
  if (from.id() == LogicalTypeId::TIMESTAMP && to.id() == LogicalTypeId::DATE) {
    return true;
  }
  if (from.id() == LogicalTypeId::DATE && to.id() == LogicalTypeId::TIMESTAMP) {
    return true;
  }
  if (from.id() == LogicalTypeId::DECIMAL && to.id() == LogicalTypeId::DECIMAL) {
    return DecimalType::GetWidth(to) >= DecimalType::GetWidth(from);
  }
  if (to.id() == LogicalTypeId::BIGINT) {
    switch (from.id()) {
      case LogicalTypeId::TINYINT:
      case LogicalTypeId::SMALLINT:
      case LogicalTypeId::INTEGER:
      case LogicalTypeId::BIGINT:
        return true;
      default:
        break;
    }
  }
  if (to.id() == LogicalTypeId::DOUBLE) {
    switch (from.id()) {
      case LogicalTypeId::TINYINT:
      case LogicalTypeId::SMALLINT:
      case LogicalTypeId::INTEGER:
      case LogicalTypeId::BIGINT:
      case LogicalTypeId::FLOAT:
      case LogicalTypeId::DOUBLE:
        return true;
      default:
        break;
    }
  }
  return false;
}

bool LanceRegexpFlagsSupported(const string& flags) {
  return std::ranges::all_of(flags, [](char const c) {
    return c == 'i' || c == 's' || c == ' ' || c == '\t' || c == '\n';
  });
}

bool LanceRegexpPatternSupported(const string& pattern) {
  bool in_class = false;
  for (size_t index = 0; index < pattern.size(); index++) {
    const char ch = pattern[index];
    if (ch == '\\') {
      return false;
    }
    const bool set_operator =
        index + 1 < pattern.size() &&
        ((ch == '&' && pattern[index + 1] == '&') || (ch == '-' && pattern[index + 1] == '-') ||
         (ch == '~' && pattern[index + 1] == '~'));
    if (set_operator) {
      return false;
    }
    if (in_class) {
      if (ch == ']') {
        in_class = false;
      } else if (ch == '[') {
        return false;
      }
      continue;
    }
    if (ch == '[') {
      in_class = true;
    } else if (ch == '(' && index + 1 < pattern.size() && pattern[index + 1] == '?') {
      return false;
    }
  }
  return true;
}

bool LanceLikeOperatorOf(const string& name, LanceLikeOperatorFlags& out_flags) {
  if (name == "~~") {
    out_flags = {false, false};
  } else if (name == "~~*") {
    out_flags = {true, false};
  } else if (name == "like_escape") {
    out_flags = {false, true};
  } else if (name == "ilike_escape") {
    out_flags = {true, true};
  } else {
    return false;
  }
  return true;
}

LancePushdownFunctionKind LancePushdownFunctionKindOf(const string& name) {
  if (name == "prefix" || name == "suffix" || name == "starts_with" || name == "ends_with" ||
      name == "contains") {
    return LancePushdownFunctionKind::PREFIX;
  }
  if (name == "regexp_matches" || name == "regexp_full_match") {
    return LancePushdownFunctionKind::REGEXP;
  }
  LanceLikeOperatorFlags like_flags;
  if (LanceLikeOperatorOf(name, like_flags)) {
    return LancePushdownFunctionKind::LIKE;
  }
  return LancePushdownFunctionKind::UNSUPPORTED;
}

bool LanceLikeEscapeSupported(const string& escape) {
  return escape.size() == 1 && escape[0] == '\\';
}

namespace {

string LancePushdownShapeName(const Expression& expr) {
  if (BoundCastExpression::IsCast(expr)) {
    return "cast";
  }
  auto cls = expr.GetExpressionClass();
  switch (cls) {
    case ExpressionClass::BOUND_COLUMN_REF:
    case ExpressionClass::BOUND_REF:
      return "column_ref";
    case ExpressionClass::BOUND_CONSTANT:
      return "literal";
    case ExpressionClass::BOUND_CONJUNCTION:
      return expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND ? "and" : "or";
    case ExpressionClass::BOUND_CASE:
      return "case";
    case ExpressionClass::BOUND_OPERATOR:
      switch (expr.GetExpressionType()) {
        case ExpressionType::OPERATOR_NOT:
          return "not";
        case ExpressionType::OPERATOR_IS_NULL:
          return "is_null";
        case ExpressionType::OPERATOR_IS_NOT_NULL:
          return "is_not_null";
        case ExpressionType::COMPARE_IN:
          return "in_list";
        case ExpressionType::COMPARE_NOT_IN:
          return "not_in_list";
        default:
          break;
      }
      break;
    case ExpressionClass::BOUND_FUNCTION: {
      const auto& fn = expr.Cast<BoundFunctionExpression>();
      if (BoundComparisonExpression::IsComparison(expr)) {
        return "comparison";
      }
      if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
        return "between";
      }
      auto name = fn.Function().GetName().GetIdentifierName();
      if (name.empty()) {
        return "scalar_function";
      }
      return name;
    }
    default:
      break;
  }
  auto class_name = ExpressionClassToString(cls);
  return class_name.empty() ? "expression" : ::hyleon::common::FoldAscii(class_name);
}

}  // namespace

namespace {

struct LancePushdownWalk {
  LancePushdownColumnResolver resolve_column;
  LancePushdownTarget target;
  LancePushdownVerdict verdict;

  LancePushdownWalk(LancePushdownColumnResolver resolve_column, LancePushdownTarget target)
      : resolve_column(std::move(resolve_column)), target(target) {}

  bool Reject(const Expression& expr, LancePushdownReject reason) {
    verdict.pushable = false;
    verdict.reason = reason;
    verdict.shape = LancePushdownShapeName(expr);
    return false;
  }

  bool Walk(const Expression& expr) {
    if (expr.HasParameter()) {
      return Reject(expr, LancePushdownReject::PARAMETER);
    }
    if (expr.IsVolatile()) {
      return Reject(expr, LancePushdownReject::VOLATILE);
    }
    if (target == LancePushdownTarget::ExecMessage && expr.CanThrow()) {
      return Reject(expr, LancePushdownReject::THROWS);
    }
    bool resolved = false;
    const bool resolved_ok = WalkResolvedColumn(expr, resolved);
    if (resolved) {
      return resolved_ok;
    }
    auto cls = expr.GetExpressionClass();
    if (cls == ExpressionClass::BOUND_REF || cls == ExpressionClass::BOUND_COLUMN_REF) {
      return Reject(expr, LancePushdownReject::COLUMN);
    }
    if (cls == ExpressionClass::BOUND_CONSTANT) {
      return WalkConstant(expr);
    }
    if (BoundCastExpression::IsCast(expr)) {
      return WalkCast(expr);
    }
    if (cls == ExpressionClass::BOUND_FUNCTION) {
      return WalkFunction(expr);
    }
    if (cls == ExpressionClass::BOUND_CONJUNCTION) {
      return WalkConjunction(expr);
    }
    if (cls == ExpressionClass::BOUND_OPERATOR) {
      return WalkOperator(expr);
    }
    return Reject(expr, LancePushdownReject::SHAPE);
  }

  bool WalkResolvedColumn(const Expression& expr, bool& resolved) {
    resolved = false;
    if (resolve_column == nullptr) {
      return true;
    }
    vector<string> segments;
    LogicalType leaf_type;
    if (!resolve_column(expr, segments, leaf_type)) {
      return true;
    }
    resolved = true;
    if (segments.empty()) {
      return Reject(expr, LancePushdownReject::COLUMN);
    }
    if (!LanceFilterIRSupportsLogicalType(leaf_type)) {
      return Reject(expr, LancePushdownReject::TYPE);
    }
    return true;
  }

  bool WalkConstant(const Expression& expr) {
    string literal_ir;
    if (!TryEncodeLanceExprIRLiteral(expr.Cast<BoundConstantExpression>().GetValue(), literal_ir)) {
      return Reject(expr, LancePushdownReject::TYPE);
    }
    return true;
  }

  bool WalkCast(const Expression& expr) {
    const auto& cast = expr.Cast<BoundFunctionExpression>();
    if (BoundCastExpression::IsTryCast(cast)) {
      return Reject(expr, LancePushdownReject::CAST);
    }
    const auto& child = BoundCastExpression::Child(cast);
    if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return Reject(expr, LancePushdownReject::CAST);
    }
    string literal_ir;
    Value value;
    if (!LanceTryCastConstant(child.Cast<BoundConstantExpression>().GetValue(),
                              cast.GetReturnType(), value)) {
      return Reject(expr, LancePushdownReject::CAST);
    }
    if (!TryEncodeLanceExprIRLiteral(value, literal_ir)) {
      return Reject(expr, LancePushdownReject::TYPE);
    }
    return true;
  }

  bool WalkFunction(const Expression& expr) {
    const auto& fn = expr.Cast<BoundFunctionExpression>();
    const auto& children = fn.GetChildren();
    for (const auto& child : children) {
      if (!child) {
        return Reject(expr, LancePushdownReject::SHAPE);
      }
    }
    if (BoundComparisonExpression::IsComparison(expr)) {
      return WalkComparison(expr, fn);
    }
    if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN && children.size() == 3) {
      return WalkBetween(expr, fn);
    }
    auto name = fn.Function().GetName().GetIdentifierName();
    switch (LancePushdownFunctionKindOf(name)) {
      case LancePushdownFunctionKind::PREFIX:
        return WalkPrefixFunction(expr, children);
      case LancePushdownFunctionKind::REGEXP:
        return WalkRegexpFunction(expr, children);
      case LancePushdownFunctionKind::LIKE:
        return WalkLikeFunction(expr, name, children);
      case LancePushdownFunctionKind::UNSUPPORTED:
        return Reject(expr, LancePushdownReject::FUNCTION);
    }
    return Reject(expr, LancePushdownReject::FUNCTION);
  }

  bool WalkComparison(const Expression& expr, const BoundFunctionExpression& fn) {
    uint8_t op = 0;
    if (!TryEncodeLanceExprIRComparisonOp(expr.GetExpressionType(), op)) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    return Walk(BoundComparisonExpression::Left(fn)) && Walk(BoundComparisonExpression::Right(fn));
  }

  bool WalkBetween(const Expression& expr, const BoundFunctionExpression& fn) {
    uint8_t lower_op = 0;
    uint8_t upper_op = 0;
    if (!TryEncodeLanceExprIRComparisonOp(BoundBetweenExpression::LowerComparisonType(fn),
                                          lower_op) ||
        !TryEncodeLanceExprIRComparisonOp(BoundBetweenExpression::UpperComparisonType(fn),
                                          upper_op)) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    return Walk(BoundBetweenExpression::Input(fn)) &&
           Walk(BoundBetweenExpression::LowerBound(fn)) &&
           Walk(BoundBetweenExpression::UpperBound(fn));
  }

  bool WalkPrefixFunction(const Expression& expr, const vector<unique_ptr<Expression>>& children) {
    if (children.size() != 2) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    string needle;
    if (!LanceTryGetNonNullVarcharConstant(*children[1], needle)) {
      return Reject(expr, LancePushdownReject::PATTERN);
    }
    return Walk(*children[0]);
  }

  bool WalkRegexpFunction(const Expression& expr, const vector<unique_ptr<Expression>>& children) {
    if (children.size() != 2 && children.size() != 3) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    string pattern;
    if (!LanceTryGetNonNullVarcharConstant(*children[1], pattern)) {
      return Reject(expr, LancePushdownReject::PATTERN);
    }
    if (!LanceRegexpPatternSupported(pattern)) {
      return Reject(expr, LancePushdownReject::PATTERN);
    }
    if (children.size() == 3) {
      string flags;
      if (!LanceTryGetNonNullVarcharConstant(*children[2], flags)) {
        return Reject(expr, LancePushdownReject::PATTERN);
      }
      if (!LanceRegexpFlagsSupported(flags)) {
        return Reject(expr, LancePushdownReject::OPTIONS);
      }
    }
    return Walk(*children[0]);
  }

  bool WalkLikeFunction(const Expression& expr, const string& name,
                        const vector<unique_ptr<Expression>>& children) {
    LanceLikeOperatorFlags flags;
    if (!LanceLikeOperatorOf(name, flags)) {
      return Reject(expr, LancePushdownReject::FUNCTION);
    }
    if ((flags.has_escape && children.size() != 3) || (!flags.has_escape && children.size() != 2)) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    string pattern;
    if (!LanceTryGetNonNullVarcharConstant(*children[1], pattern)) {
      return Reject(expr, LancePushdownReject::PATTERN);
    }
    if (flags.has_escape) {
      string escape;
      if (!LanceTryGetNonNullVarcharConstant(*children[2], escape)) {
        return Reject(expr, LancePushdownReject::OPTIONS);
      }
      if (!LanceLikeEscapeSupported(escape)) {
        return Reject(expr, LancePushdownReject::OPTIONS);
      }
    }
    return Walk(*children[0]);
  }

  bool WalkConjunction(const Expression& expr) {
    const auto& conj = expr.Cast<BoundConjunctionExpression>();
    if (expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
        expr.GetExpressionType() != ExpressionType::CONJUNCTION_OR) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    if (conj.GetChildren().empty()) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    for (const auto& child : conj.GetChildren()) {
      if (!child) {
        return Reject(expr, LancePushdownReject::SHAPE);
      }
      if (!Walk(*child)) {
        return false;
      }
    }
    return true;
  }

  bool WalkOperator(const Expression& expr) {
    const auto& op = expr.Cast<BoundOperatorExpression>();
    const auto& children = op.GetChildren();
    if (expr.GetExpressionType() == ExpressionType::OPERATOR_NOT) {
      if (children.size() != 1 || !children[0]) {
        return Reject(expr, LancePushdownReject::SHAPE);
      }
      return Walk(*children[0]);
    }
    if (expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL ||
        expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL) {
      if (children.size() != 1 || !children[0]) {
        return Reject(expr, LancePushdownReject::SHAPE);
      }
      return Walk(*children[0]);
    }
    if (expr.GetExpressionType() == ExpressionType::COMPARE_IN ||
        expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN) {
      return WalkInList(expr, children);
    }
    return Reject(expr, LancePushdownReject::SHAPE);
  }

  bool WalkInList(const Expression& expr, const vector<unique_ptr<Expression>>& children) {
    if (children.size() < 2 || !children[0]) {
      return Reject(expr, LancePushdownReject::SHAPE);
    }
    if (!Walk(*children[0])) {
      return false;
    }
    for (idx_t i = 1; i < children.size(); i++) {
      if (!children[i] || children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
        return Reject(expr, LancePushdownReject::PATTERN);
      }
      string item_ir;
      if (!TryEncodeLanceExprIRLiteral(children[i]->Cast<BoundConstantExpression>().GetValue(),
                                       item_ir)) {
        return Reject(expr, LancePushdownReject::TYPE);
      }
    }
    return true;
  }
};

bool ExecValueHasOnlyReproducibleCasts(const Expression& expr) {
  if (BoundCastExpression::IsCast(expr)) {
    const auto& cast = expr.Cast<BoundFunctionExpression>();
    if (BoundCastExpression::IsTryCast(cast) ||
        !LanceExecCastIsReproducible(BoundCastExpression::Child(cast).GetReturnType(),
                                     cast.GetReturnType())) {
      return false;
    }
  }
  bool safe = true;
  ExpressionIterator::EnumerateChildren(expr, [&](const Expression& child) {
    if (safe && !ExecValueHasOnlyReproducibleCasts(child)) {
      safe = false;
    }
  });
  return safe;
}

bool ExecGroupExprIsPushdownable(const Expression& expr) {
  if (expr.HasParameter() || expr.IsVolatile()) {
    return false;
  }
  if (!ExecValueHasOnlyReproducibleCasts(expr)) {
    return false;
  }
  if (!expr.CanThrow()) {
    return true;
  }
  if (!BoundCastExpression::IsCast(expr)) {
    return false;
  }
  const auto& cast = expr.Cast<BoundFunctionExpression>();
  if (BoundCastExpression::IsTryCast(cast)) {
    return false;
  }
  const auto& child = BoundCastExpression::Child(cast);
  if (!LanceExecCastIsReproducible(child.GetReturnType(), cast.GetReturnType())) {
    return false;
  }
  return ExecGroupExprIsPushdownable(child);
}

}  // namespace

LancePushdownVerdict CheckLancePushdown(const Expression& expr,
                                        const LancePushdownColumnResolver& resolve_column,
                                        LancePushdownTarget target) {
  LancePushdownWalk walk(resolve_column, target);
  walk.verdict.shape = LancePushdownShapeName(expr);
  walk.Walk(expr);
  return walk.verdict;
}

LancePushdownVerdict CheckLanceExecValuePushdown(const Expression& expr, bool aggregate_argument) {
  LancePushdownVerdict verdict;
  verdict.shape = LancePushdownShapeName(expr);
  bool const pushable = aggregate_argument ? ExecValueHasOnlyReproducibleCasts(expr)
                                           : ExecGroupExprIsPushdownable(expr);
  if (pushable) {
    return verdict;
  }
  verdict.pushable = false;
  if (aggregate_argument) {
    verdict.reason = LancePushdownReject::CAST;
    return verdict;
  }
  const bool try_cast = BoundCastExpression::IsCast(expr) &&
                        BoundCastExpression::IsTryCast(expr.Cast<BoundFunctionExpression>());
  if (expr.HasParameter()) {
    verdict.reason = LancePushdownReject::PARAMETER;
  } else if (expr.IsVolatile()) {
    verdict.reason = LancePushdownReject::VOLATILE;
  } else if (try_cast) {
    verdict.reason = LancePushdownReject::CAST;
  } else {
    verdict.reason = LancePushdownReject::THROWS;
  }
  return verdict;
}

}  // namespace hyleon::sql
