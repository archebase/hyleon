#include "lance_filter_ir.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "hyleon/env.hpp"
#include "lance_common.hpp"
#include "lance_expr_ir.hpp"
#include "lance_probe_guard.hpp"
#include "lance_pushdown_guard.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <utility>

namespace duckdb {

bool LanceFilterIRSupportsLogicalType(const LogicalType& type) {
  return LanceExprIRSupportsLogicalType(type);
}

static constexpr std::array<char, 4> LANCE_FILTER_IR_MAGIC = {'L', 'F', 'T', '1'};

namespace {

string LanceFilterIREncodeMessage(const string& root_node) {
  string out;
  out.append(LANCE_FILTER_IR_MAGIC.data(), LANCE_FILTER_IR_MAGIC.size());
  out.append(root_node);
  return out;
}

bool TryResolveLanceColumnPath(const ColumnIndex& col_index, const vector<string>& names,
                               const vector<LogicalType>& types, vector<string>& out_segments,
                               LogicalType& out_type) {
  if (col_index.IsVirtualColumn()) {
    return false;
  }
  auto col_id = col_index.GetPrimaryIndex();
  if (col_id >= names.size() || col_id >= types.size()) {
    return false;
  }
  out_segments = {names[col_id]};
  out_type = types[col_id];
  for (const auto& child : col_index.GetChildIndexes()) {
    if (!child.GetChildIndexes().empty() || out_type.id() != LogicalTypeId::STRUCT ||
        child.GetPrimaryIndex() >= StructType::GetChildCount(out_type)) {
      return false;
    }
    out_segments.push_back(
        StructType::GetChildName(out_type, child.GetPrimaryIndex()).GetIdentifierName());
    out_type = StructType::GetChildType(out_type, child.GetPrimaryIndex());
  }
  return true;
}

optional_idx LanceStructChildIndexByName(const LogicalType& type, const string& child_name) {
  for (idx_t i = 0; i < StructType::GetChildCount(type); i++) {
    if (StructType::GetChildName(type, i).GetIdentifierName() == child_name) {
      return {i};
    }
  }
  return {};
}

optional_idx LanceStructChildIndexAt(const Value& value) {
  Value cast_value;
  if (!LanceTryCastConstant(value, LogicalType::BIGINT, cast_value)) {
    return {};
  }
  const auto one_based = cast_value.GetValue<int64_t>();
  if (one_based <= 0) {
    return {};
  }
  return {NumericCast<idx_t>(one_based - 1)};
}

bool TryAppendLanceStructChild(const LogicalType& parent_type, optional_idx child_idx,
                               vector<string>& segments, LogicalType& type) {
  if (!child_idx.IsValid() || child_idx.GetIndex() >= StructType::GetChildCount(parent_type)) {
    return false;
  }
  segments.push_back(
      StructType::GetChildName(parent_type, child_idx.GetIndex()).GetIdentifierName());
  type = StructType::GetChildType(parent_type, child_idx.GetIndex());
  return true;
}

bool TryAppendLanceStructExtractChild(const string& name, const Value& value,
                                      vector<string>& segments, LogicalType& type) {
  if (value.IsNull()) {
    return false;
  }
  if (name != "struct_extract") {
    if (type.id() != LogicalTypeId::STRUCT) {
      return false;
    }
    return TryAppendLanceStructChild(type, LanceStructChildIndexAt(value), segments, type);
  }
  if (value.type().id() != LogicalTypeId::VARCHAR) {
    return false;
  }
  const auto child_name = value.GetValue<string>();
  if (type.id() != LogicalTypeId::STRUCT) {
    return !segments.empty() && segments.back() == child_name;
  }
  return TryAppendLanceStructChild(type, LanceStructChildIndexByName(type, child_name), segments,
                                   type);
}

struct LanceColumnRefScope {
  optional_idx expected_table_index;
  optional_idx placeholder_col_id;
};

struct LanceColumnRefPath {
  vector<string> segments;
  LogicalType type;
};

bool TryResolveLanceColumnRefSegments(const vector<ColumnIndex>& column_ids,
                                      const vector<string>& names, const vector<LogicalType>& types,
                                      bool exclude_computed_columns,
                                      const LanceColumnRefScope& scope, const Expression& expr,
                                      LanceColumnRefPath& out_path) {
  std::function<bool(const Expression&, vector<string>&, LogicalType&)> build;
  build = [&](const Expression& node, vector<string>& segments, LogicalType& type) -> bool {
    const auto expression_class = node.GetExpressionClass();
    if (expression_class == ExpressionClass::BOUND_COLUMN_REF) {
      const auto& ref = node.Cast<BoundColumnRefExpression>();
      if (ref.Depth() != 0 ||
          (scope.expected_table_index.IsValid() &&
           ref.Binding().table_index.index != scope.expected_table_index.GetIndex()) ||
          ref.Binding().column_index >= column_ids.size()) {
        return false;
      }
      return TryResolveLanceColumnPath(column_ids[ref.Binding().column_index], names, types,
                                       segments, type);
    }
    if (expression_class == ExpressionClass::BOUND_REF) {
      if (scope.placeholder_col_id.IsValid()) {
        auto col_id = scope.placeholder_col_id.GetIndex();
        if (col_id >= names.size() || col_id >= types.size()) {
          return false;
        }
        segments = {names[col_id]};
        type = types[col_id];
        return true;
      }
      const auto& ref = node.Cast<BoundReferenceExpression>();
      if (ref.Index() >= column_ids.size()) {
        return false;
      }
      return TryResolveLanceColumnPath(column_ids[ref.Index()], names, types, segments, type);
    }
    if (expression_class != ExpressionClass::BOUND_FUNCTION) {
      return false;
    }
    const auto& fn = node.Cast<BoundFunctionExpression>();
    const auto name = fn.Function().GetName().GetIdentifierName();
    const auto& children = fn.GetChildren();
    if ((name != "struct_extract" && name != "struct_extract_at") || children.size() != 2 ||
        !children[0] || !children[1] ||
        children[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return false;
    }
    if (!build(*children[0], segments, type)) {
      return false;
    }
    return TryAppendLanceStructExtractChild(
        name, children[1]->Cast<BoundConstantExpression>().GetValue(), segments, type);
  };
  return build(expr, out_path.segments, out_path.type) && !out_path.segments.empty() &&
         (!exclude_computed_columns || !IsComputedSearchColumn(out_path.segments[0]));
}

}

using LanceFilterIRColumnResolver =
    std::function<bool(const Expression&, vector<string>&, LogicalType&)>;

using LanceFilterIRExprBuilder = std::function<bool(const Expression&, string&)>;

namespace {

bool TryBuildLanceFilterIRLiteralOrCast(const Expression& node, string& result) {
  if (node.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
    return TryEncodeLanceExprIRLiteral(node.Cast<BoundConstantExpression>().GetValue(), result);
  }
  const auto& cast = node.Cast<BoundFunctionExpression>();
  if (BoundCastExpression::IsTryCast(cast)) {
    return false;
  }
  const auto& child = BoundCastExpression::Child(cast);
  if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
    return false;
  }
  Value value;
  if (!LanceTryCastConstant(child.Cast<BoundConstantExpression>().GetValue(), cast.GetReturnType(),
                            value)) {
    return false;
  }
  return TryEncodeLanceExprIRLiteral(value, result);
}

bool TryBuildLanceFilterIRColumnRef(const LogicalType& leaf_type, const vector<string>& segments,
                                    string& result) {
  if (!TryEncodeLanceExprIRColumnRef(segments, result)) {
    return false;
  }
  if (leaf_type.id() != LogicalTypeId::BOOLEAN) {
    return true;
  }
  string cast_result;
  if (!TryEncodeLanceExprIRCast(result, LogicalType::BOOLEAN, cast_result)) {
    return false;
  }
  result = std::move(cast_result);
  return true;
}

bool TryBuildLanceFilterIRComparison(const BoundFunctionExpression& fn, string& result,
                                     const LanceFilterIRExprBuilder& build) {
  uint8_t op = 0;
  if (!TryEncodeLanceExprIRComparisonOp(fn.GetExpressionType(), op)) {
    return false;
  }
  string left;
  string right;
  if (!build(BoundComparisonExpression::Left(fn), left) ||
      !build(BoundComparisonExpression::Right(fn), right)) {
    return false;
  }
  return TryEncodeLanceExprIRComparison(op, left, right, result);
}

bool TryBuildLanceFilterIRBetween(const BoundFunctionExpression& fn, string& result,
                                  const LanceFilterIRExprBuilder& build) {
  uint8_t lower_op = 0;
  uint8_t upper_op = 0;
  if (!TryEncodeLanceExprIRComparisonOp(BoundBetweenExpression::LowerComparisonType(fn),
                                        lower_op) ||
      !TryEncodeLanceExprIRComparisonOp(BoundBetweenExpression::UpperComparisonType(fn),
                                        upper_op)) {
    return false;
  }
  string input;
  string lower;
  string upper;
  if (!build(BoundBetweenExpression::Input(fn), input) ||
      !build(BoundBetweenExpression::LowerBound(fn), lower) ||
      !build(BoundBetweenExpression::UpperBound(fn), upper)) {
    return false;
  }
  string lower_cmp;
  string upper_cmp;
  if (!TryEncodeLanceExprIRComparison(lower_op, input, lower, lower_cmp) ||
      !TryEncodeLanceExprIRComparison(upper_op, input, upper, upper_cmp)) {
    return false;
  }
  vector<string> parts;
  parts.push_back(std::move(lower_cmp));
  parts.push_back(std::move(upper_cmp));
  return TryEncodeLanceExprIRAnd(parts, result);
}

bool TryBuildLanceFilterIRCaseFunction(const string& name, const BoundFunctionExpression& fn,
                                       string& result, const LanceFilterIRExprBuilder& build) {
  const auto& children = fn.GetChildren();
  if (children.size() != 1) {
    return false;
  }
  string input;
  if (!build(*children[0], input)) {
    return false;
  }
  return TryEncodeLanceExprIRScalarFunction(name, vector<string>{std::move(input)}, result);
}

bool TryEncodeLanceFilterIRVarcharConstant(const Expression& expr, string& result) {
  string value;
  return LanceTryGetNonNullVarcharConstant(expr, value) &&
         TryEncodeLanceExprIRLiteral(Value(value), result);
}

bool TryBuildLanceFilterIRPrefixFunction(const string& name, const BoundFunctionExpression& fn,
                                         string& result, const LanceFilterIRExprBuilder& build) {
  const auto& children = fn.GetChildren();
  if (children.size() != 2) {
    return false;
  }
  string lance_name = name;
  if (name == "prefix") {
    lance_name = "starts_with";
  } else if (name == "suffix") {
    lance_name = "ends_with";
  }
  string input;
  string needle_ir;
  if (!build(*children[0], input) ||
      !TryEncodeLanceFilterIRVarcharConstant(*children[1], needle_ir)) {
    return false;
  }
  return TryEncodeLanceExprIRScalarFunction(
      lance_name, vector<string>{std::move(input), std::move(needle_ir)}, result);
}

bool TryBuildLanceFilterIRRegexpFunction(const string& name, const BoundFunctionExpression& fn,
                                         string& result, const LanceFilterIRExprBuilder& build) {
  const auto& children = fn.GetChildren();
  if (children.size() != 2 && children.size() != 3) {
    return false;
  }
  string input;
  if (!build(*children[0], input)) {
    return false;
  }
  string pattern_ir;
  if (!TryEncodeLanceFilterIRVarcharConstant(*children[1], pattern_ir)) {
    return false;
  }
  bool const has_flags = children.size() == 3;
  string flags_ir;
  if (has_flags) {
    string flags_value;
    if (!LanceTryGetNonNullVarcharConstant(*children[2], flags_value) ||
        !LanceRegexpFlagsSupported(flags_value) ||
        !TryEncodeLanceExprIRLiteral(Value(flags_value), flags_ir)) {
      return false;
    }
  }
  uint8_t const mode = name == "regexp_full_match" ? LANCE_EXPR_IR_REGEXP_MODE_FULL_MATCH
                                                   : LANCE_EXPR_IR_REGEXP_MODE_PARTIAL_MATCH;
  return TryEncodeLanceExprIRRegexp(mode, has_flags, input, pattern_ir, flags_ir, result);
}

bool RewriteCustomLikeEscape(const string& pattern, char escape, string& out) {
  out.clear();
  out.reserve(pattern.size() + 2);
  for (size_t index = 0; index < pattern.size(); index++) {
    const char current = pattern[index];
    if (current == escape) {
      if (index + 1 >= pattern.size()) {
        return false;
      }
      out.push_back('\\');
      out.push_back(pattern[++index]);
    } else if (current == '\\') {
      out += "\\\\";
    } else {
      out.push_back(current);
    }
  }
  return true;
}

bool TryBuildLanceFilterIRLikeFunction([[maybe_unused]] const string& name,
                                       const BoundFunctionExpression& fn, string& result,
                                       const LanceFilterIRExprBuilder& build) {
  const auto& children = fn.GetChildren();
  LanceLikeOperatorFlags flags;
  if (!LanceLikeOperatorOf(name, flags)) {
    return false;
  }
  if ((flags.has_escape && children.size() != 3) || (!flags.has_escape && children.size() != 2)) {
    return false;
  }
  string input;
  if (!build(*children[0], input)) {
    return false;
  }
  string pattern;
  if (!LanceTryGetNonNullVarcharConstant(*children[1], pattern)) {
    return false;
  }
  const bool has_escape = flags.has_escape;
  uint8_t escape_char = 0;
  if (has_escape) {
    string escape_value;
    if (!LanceTryGetNonNullVarcharConstant(*children[2], escape_value) ||
        !LanceLikeEscapeSupported(escape_value)) {
      return false;
    }
    escape_char = static_cast<uint8_t>(escape_value[0]);
    if (escape_char != '\\') {
      string rewritten;
      if (!RewriteCustomLikeEscape(pattern, static_cast<char>(escape_char), rewritten)) {
        return false;
      }
      pattern = std::move(rewritten);
      escape_char = static_cast<uint8_t>('\\');
    }
  }
  string pattern_ir;
  if (!TryEncodeLanceExprIRLiteral(Value(pattern), pattern_ir)) {
    return false;
  }
  return TryEncodeLanceExprIRLike(flags.case_insensitive, has_escape, escape_char, input,
                                  pattern_ir, result);
}

bool TryBuildLanceFilterIRFunction(const Expression& node, string& result,
                                   const LanceFilterIRExprBuilder& build) {
  const auto& fn = node.Cast<BoundFunctionExpression>();
  const auto& children = fn.GetChildren();
  for (const auto& child : children) {
    if (!child) {
      return false;
    }
  }
  if (BoundComparisonExpression::IsComparison(node)) {
    return TryBuildLanceFilterIRComparison(fn, result, build);
  }
  if (node.GetExpressionType() == ExpressionType::COMPARE_BETWEEN && children.size() == 3) {
    return TryBuildLanceFilterIRBetween(fn, result, build);
  }
  auto name = fn.Function().GetName().GetIdentifierName();
  switch (LancePushdownFunctionKindOf(name)) {
    case LancePushdownFunctionKind::CASE:
      return TryBuildLanceFilterIRCaseFunction(name, fn, result, build);
    case LancePushdownFunctionKind::PREFIX:
      return TryBuildLanceFilterIRPrefixFunction(name, fn, result, build);
    case LancePushdownFunctionKind::REGEXP:
      return TryBuildLanceFilterIRRegexpFunction(name, fn, result, build);
    case LancePushdownFunctionKind::LIKE:
      return TryBuildLanceFilterIRLikeFunction(name, fn, result, build);
    case LancePushdownFunctionKind::UNSUPPORTED:
      return false;
  }
  return false;
}

bool TryBuildLanceFilterIRConjunction(const Expression& node, string& result,
                                      const LanceFilterIRExprBuilder& build) {
  const auto& conj = node.Cast<BoundConjunctionExpression>();
  bool is_and = false;
  if (node.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
    is_and = true;
  } else if (node.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
    is_and = false;
  } else {
    return false;
  }
  vector<string> parts;
  for (const auto& child : conj.GetChildren()) {
    if (!child) {
      return false;
    }
    string part;
    if (!build(*child, part)) {
      return false;
    }
    parts.push_back(std::move(part));
  }
  return is_and ? TryEncodeLanceExprIRAnd(parts, result) : TryEncodeLanceExprIROr(parts, result);
}

bool TryBuildLanceFilterIROperator(const Expression& node, string& result,
                                   const LanceFilterIRExprBuilder& build) {
  const auto& op = node.Cast<BoundOperatorExpression>();
  const auto& children = op.GetChildren();
  if (node.GetExpressionType() == ExpressionType::OPERATOR_NOT && children.size() == 1) {
    string child;
    return children[0] && build(*children[0], child) && TryEncodeLanceExprIRNot(child, result);
  }
  if ((node.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL ||
       node.GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL) &&
      children.size() == 1) {
    string child;
    if (!children[0] || !build(*children[0], child)) {
      return false;
    }
    return node.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL
               ? TryEncodeLanceExprIRIsNull(child, result)
               : TryEncodeLanceExprIRIsNotNull(child, result);
  }
  if ((node.GetExpressionType() == ExpressionType::COMPARE_IN ||
       node.GetExpressionType() == ExpressionType::COMPARE_NOT_IN) &&
      children.size() >= 2) {
    string input;
    if (!children[0] || !build(*children[0], input)) {
      return false;
    }
    vector<string> values;
    for (idx_t i = 1; i < children.size(); i++) {
      if (!children[i] || children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
        return false;
      }
      string value;
      if (!TryEncodeLanceExprIRLiteral(children[i]->Cast<BoundConstantExpression>().GetValue(),
                                       value)) {
        return false;
      }
      values.push_back(std::move(value));
    }
    return TryEncodeLanceExprIRInList(node.GetExpressionType() == ExpressionType::COMPARE_NOT_IN,
                                      input, values, result);
  }
  return false;
}

bool TryBuildLanceFilterExpression(const Expression& expr, string& out_ir,
                                   const LanceFilterIRColumnResolver& resolve_column) {
  LanceFilterIRExprBuilder build;
  build = [&](const Expression& node, string& result) -> bool {
    if (resolve_column) {
      vector<string> segments;
      LogicalType leaf_type;
      if (resolve_column(node, segments, leaf_type) && !segments.empty() &&
          LanceFilterIRSupportsLogicalType(leaf_type) &&
          TryBuildLanceFilterIRColumnRef(leaf_type, segments, result)) {
        return true;
      }
    }
    auto cls = node.GetExpressionClass();
    if (cls == ExpressionClass::BOUND_REF || cls == ExpressionClass::BOUND_COLUMN_REF) {
      return false;
    }
    if (cls == ExpressionClass::BOUND_CONSTANT) {
      return TryBuildLanceFilterIRLiteralOrCast(node, result);
    }
    if (BoundCastExpression::IsCast(node)) {
      return TryBuildLanceFilterIRLiteralOrCast(node, result);
    }
    if (cls == ExpressionClass::BOUND_FUNCTION) {
      return TryBuildLanceFilterIRFunction(node, result, build);
    }
    if (cls == ExpressionClass::BOUND_CONJUNCTION) {
      return TryBuildLanceFilterIRConjunction(node, result, build);
    }
    if (cls == ExpressionClass::BOUND_OPERATOR) {
      return TryBuildLanceFilterIROperator(node, result, build);
    }
    return false;
  };
  return build(expr, out_ir);
}

bool LancePushdownVerifyEnabled() {
  return hyleon::env::IsSet("LANCE_PUSHDOWN_VERIFY");
}

void ThrowLancePushdownDisagreement(const Expression& expr, const LancePushdownVerdict& verdict,
                                    bool encoded) {
  throw IOException("Lance pushdown gate and encoder disagree on \"%s\": gate=%s encoder=%s",
                    expr.ToString(), verdict.ToString(), encoded ? "accepted" : "refused");
}

bool TryEncodeGatedLanceFilterExpression(const Expression& expr,
                                         const LanceFilterIRColumnResolver& resolve_column,
                                         LancePushdownTarget target, string& out_ir,
                                         LancePushdownVerdict* out_verdict) {
  auto verdict = CheckLancePushdown(expr, resolve_column, target);
  if (out_verdict != nullptr) {
    *out_verdict = verdict;
  }
  if (!verdict.pushable) {
    if (LancePushdownVerifyEnabled() &&
        TryBuildLanceFilterExpression(expr, out_ir, resolve_column)) {
      ThrowLancePushdownDisagreement(expr, verdict, true);
    }
    return false;
  }
  if (!TryBuildLanceFilterExpression(expr, out_ir, resolve_column)) {
    if (LancePushdownVerifyEnabled()) {
      ThrowLancePushdownDisagreement(expr, verdict, false);
    }
    return false;
  }
  return true;
}

bool TryBuildLanceTableFilterIRExpr(const LanceFilterIRColumnResolver& resolve_column,
                                    const TableFilter& filter, string& out_ir) {
  if (filter.filter_type != TableFilterType::EXPRESSION_FILTER) {
    return false;
  }
  const auto& expression_filter = filter.Cast<ExpressionFilter>();
  return expression_filter.expr &&
         TryEncodeGatedLanceFilterExpression(*expression_filter.expr, resolve_column,
                                             LancePushdownTarget::SCAN_FILTER, out_ir, nullptr);
}

}

void TryBuildLanceTableFilterIRParts(const vector<ColumnIndex>& scan_column_ids,
                                     const vector<string>& names, const vector<LogicalType>& types,
                                     const TableFilterSet& filters, bool exclude_computed_columns,
                                     LanceFilterIRBuildResult& out_result) {
  out_result.parts.clear();
  out_result.column_ids.clear();
  out_result.pushed_predicates.clear();
  out_result.rejected_predicates.clear();
  if (filters.FilterCount() == 0) {
    return;
  }
  auto mark_unpushed = [&]() {
    out_result.all_filters_pushed = false;
    out_result.all_prefilterable_filters_pushed = false;
  };
  auto describe_filter = [](const vector<string>& segments, const LogicalType& leaf_type,
                            const TableFilter& filter) {
    if (filter.filter_type == TableFilterType::EXPRESSION_FILTER &&
        !filter.Cast<ExpressionFilter>().column_indexes.empty()) {
      return string();
    }
    ColumnBinding const binding(TableIndex(0), ProjectionIndex(0));
    BoundColumnRefExpression const column(Identifier(StringUtil::Join(segments, ".")), leaf_type,
                                          binding);
    auto expression = filter.ToExpression(column);
    return expression ? expression->ToString() : string();
  };
  auto reject = [&](const string& predicate) {
    mark_unpushed();
    if (!predicate.empty()) {
      out_result.rejected_predicates.push_back(predicate);
    }
  };
  for (auto& entry : filters) {
    if (LanceIsTableFilterHint(entry.Filter())) {
      continue;
    }
    auto scan_col_idx = entry.GetIndex().GetIndex();
    if (scan_col_idx >= scan_column_ids.size()) {
      reject(string());
      continue;
    }
    vector<string> segments;
    LogicalType leaf_type;
    if (!TryResolveLanceColumnPath(scan_column_ids[scan_col_idx], names, types, segments,
                                   leaf_type)) {
      reject(string());
      continue;
    }
    auto predicate = describe_filter(segments, leaf_type, entry.Filter());
    if (exclude_computed_columns && IsComputedSearchColumn(segments[0])) {
      out_result.all_filters_pushed = false;
      if (!predicate.empty()) {
        out_result.rejected_predicates.push_back(predicate);
      }
      continue;
    }
    if (!LanceFilterIRSupportsLogicalType(leaf_type)) {
      reject(predicate);
      continue;
    }
    string part;
    auto filter_col_id = scan_column_ids[scan_col_idx].GetPrimaryIndex();
    if (!TryBuildLanceTableFilterIRExpr(
            [&](const Expression& node, vector<string>& node_segments, LogicalType& node_type) {
              LanceColumnRefPath path;
              if (!TryResolveLanceColumnRefSegments(
                      scan_column_ids, names, types, exclude_computed_columns,
                      {optional_idx(), optional_idx(filter_col_id)}, node, path)) {
                return false;
              }
              node_segments = std::move(path.segments);
              node_type = path.type;
              return true;
            },
            entry.Filter(), part)) {
      reject(predicate);
      continue;
    }
    out_result.column_ids.push_back(filter_col_id);
    out_result.parts.push_back(std::move(part));
    if (!predicate.empty()) {
      out_result.pushed_predicates.push_back(std::move(predicate));
    }
  }
}

LanceFilterIRBuildResult ProbeLanceTableFilterIR(LogicalGet& get, const vector<string>& names,
                                                 const vector<LogicalType>& types) {
  LanceFilterIRBuildResult result;
  if (!get.table_filters.HasFilters()) {
    return result;
  }
  TryBuildLanceTableFilterIRParts(get.GetColumnIds(), names, types, get.table_filters, false,
                                  result);
  return result;
}

LanceFilterIRBuildResult BuildLanceTableFilterIRParts(const vector<string>& names,
                                                      const vector<LogicalType>& types,
                                                      const TableFunctionInitInput& input,
                                                      bool exclude_computed_columns) {
  LanceFilterIRBuildResult result;
  if (!input.filters || input.filters->FilterCount() == 0) {
    return result;
  }
  TryBuildLanceTableFilterIRParts(input.column_indexes, names, types, *input.filters,
                                  exclude_computed_columns, result);
  return result;
}

bool TryBuildLanceExprFilterIRForColumns(const vector<ColumnIndex>& column_ids,
                                         optional_idx table_index, const vector<string>& names,
                                         const vector<LogicalType>& types,
                                         bool exclude_computed_columns, const Expression& expr,
                                         string& out_ir, const LanceFilterIRPushdown& pushdown) {
  LanceFilterIRColumnResolver const resolver = [&](const Expression& node, vector<string>& segments,
                                                   LogicalType& leaf) {
    LanceColumnRefPath path;
    if (!TryResolveLanceColumnRefSegments(column_ids, names, types, exclude_computed_columns,
                                          {table_index, optional_idx()}, node, path)) {
      return false;
    }
    segments = std::move(path.segments);
    leaf = path.type;
    return true;
  };
  return TryEncodeGatedLanceFilterExpression(expr, resolver, pushdown.target, out_ir,
                                             pushdown.out_verdict);
}

bool TryBuildLanceExprFilterIR(const LogicalGet& get, const vector<string>& names,
                               const vector<LogicalType>& types, bool exclude_computed_columns,
                               const Expression& expr, string& out_ir,
                               const LanceFilterIRPushdown& pushdown) {
  return TryBuildLanceExprFilterIRForColumns(get.GetColumnIds(),
                                             optional_idx(get.table_index.index), names, types,
                                             exclude_computed_columns, expr, out_ir, pushdown);
}

bool TryEncodeLanceFilterIRMessage(const vector<string>& parts, string& out_msg) {
  out_msg.clear();
  if (parts.empty()) {
    return true;
  }
  string root_node;
  if (parts.size() == 1) {
    root_node = parts[0];
  } else if (!TryEncodeLanceExprIRAnd(parts, root_node)) {
    return false;
  }
  out_msg = LanceFilterIREncodeMessage(root_node);
  return true;
}

}
