#include "duckdb/hyleon/functions/mcap/mcap_pushdown.hpp"
#include <cstdint>

#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb::hyleon::functions::mcap {
namespace {

bool FilterColumn(const Expression& expression, const LogicalGet& get, idx_t column_index) {
  idx_t projected = 0;
  const auto expression_class = expression.GetExpressionClass();
  if (expression_class == ExpressionClass::BOUND_REF) {
    projected = expression.Cast<BoundReferenceExpression>().Index();
  } else if (expression_class == ExpressionClass::BOUND_COLUMN_REF) {
    const auto& binding = expression.Cast<BoundColumnRefExpression>().Binding();
    if (!binding.column_index.IsValid()) {
      return false;
    }
    projected = binding.column_index;
  } else {
    return false;
  }
  const auto& column_ids = get.GetColumnIds();
  if (projected >= column_ids.size()) {
    return false;
  }
  return column_ids[projected].GetPrimaryIndex() == column_index;
}

bool ConstantTime(const Expression& expression, int64_t& value) {
  if (expression.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
    return false;
  }
  const auto& constant = expression.Cast<BoundConstantExpression>();
  if (constant.GetValue().IsNull() || !constant.GetValue().type().IsIntegral()) {
    return false;
  }
  value = constant.GetValue().GetValue<int64_t>();
  return true;
}

}

McapTimeWindow Bounds(const TimeWindow& window) {
  McapTimeWindow bounds;
  bounds.start_ns = window.has_start ? window.start_ns : 0;
  bounds.end_ns = window.has_end ? window.end_ns : 0;
  return bounds;
}

ExpressionType FlippedComparisonType(ExpressionType type) {
  switch (type) {
    case ExpressionType::COMPARE_EQUAL:
      return ExpressionType::COMPARE_EQUAL;
    case ExpressionType::COMPARE_NOTEQUAL:
      return ExpressionType::COMPARE_NOTEQUAL;
    case ExpressionType::COMPARE_LESSTHAN:
      return ExpressionType::COMPARE_GREATERTHAN;
    case ExpressionType::COMPARE_GREATERTHAN:
      return ExpressionType::COMPARE_LESSTHAN;
    case ExpressionType::COMPARE_LESSTHANOREQUALTO:
      return ExpressionType::COMPARE_GREATERTHANOREQUALTO;
    case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
      return ExpressionType::COMPARE_LESSTHANOREQUALTO;
    default:
      return type;
  }
}

void ExtractBetweenWindow(const BoundFunctionExpression& between, const LogicalGet& get,
                          idx_t column_index, TimeWindow& window) {
  if (between.GetChildren().size() != 3 ||
      !FilterColumn(*between.GetChildren()[0], get, column_index)) {
    return;
  }
  int64_t lower = 0;
  int64_t upper = 0;
  if (!ConstantTime(*between.GetChildren()[1], lower) ||
      !ConstantTime(*between.GetChildren()[2], upper)) {
    return;
  }
  if (lower >= 0) {
    window.start_ns = static_cast<uint64_t>(lower);
    window.has_start = true;
  }
  if (upper >= 0) {
    window.end_ns = static_cast<uint64_t>(upper);
    window.has_end = true;
  }
}

void ApplyComparisonBound(ExpressionType comparison_type, int64_t value, TimeWindow& window) {
  switch (comparison_type) {
    case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
      if (value >= 0) {
        window.start_ns = static_cast<uint64_t>(value);
        window.has_start = true;
      }
      break;
    case ExpressionType::COMPARE_GREATERTHAN:
      if (value >= 0) {
        window.start_ns = static_cast<uint64_t>(value) + 1;
        window.has_start = true;
      }
      break;
    case ExpressionType::COMPARE_LESSTHANOREQUALTO:
      if (value >= 0) {
        window.end_ns = static_cast<uint64_t>(value);
        window.has_end = true;
      }
      break;
    case ExpressionType::COMPARE_LESSTHAN:
      if (value > 0) {
        window.end_ns = static_cast<uint64_t>(value) - 1;
        window.has_end = true;
      }
      break;
    default:
      break;
  }
}

void ExtractComparisonWindow(const BoundFunctionExpression& comparison, const LogicalGet& get,
                             idx_t column_index, TimeWindow& window) {
  bool column_on_left = false;
  if (FilterColumn(BoundComparisonExpression::Left(comparison), get, column_index)) {
    column_on_left = true;
  } else if (FilterColumn(BoundComparisonExpression::Right(comparison), get, column_index)) {
    column_on_left = false;
  } else {
    return;
  }
  const ExpressionType raw_type = comparison.GetExpressionType();
  const ExpressionType comparison_type =
      column_on_left ? raw_type : FlippedComparisonType(raw_type);
  const Expression& constant_side = column_on_left ? BoundComparisonExpression::Right(comparison)
                                                   : BoundComparisonExpression::Left(comparison);
  int64_t value = 0;
  if (!ConstantTime(constant_side, value)) {
    return;
  }
  ApplyComparisonBound(comparison_type, value, window);
}

void ExtractTimeWindow(const LogicalGet& get, const vector<unique_ptr<Expression>>& filters,
                       idx_t column_index, TimeWindow& window) {
  for (const auto& filter : filters) {
    if (filter->GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
      ExtractBetweenWindow(filter->Cast<BoundFunctionExpression>(), get, column_index, window);
      continue;
    }
    if (!BoundComparisonExpression::IsComparison(*filter)) {
      continue;
    }
    ExtractComparisonWindow(filter->Cast<BoundFunctionExpression>(), get, column_index, window);
  }
}
}
