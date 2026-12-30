#include "catch.hpp"

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace {

using duckdb::BoundColumnRefExpression;
using duckdb::BoundComparisonExpression;
using duckdb::BoundConstantExpression;
using duckdb::BoundReferenceExpression;
using duckdb::ColumnBinding;
using duckdb::ExpressionType;
using duckdb::LogicalType;
using duckdb::Value;

duckdb::unique_ptr<duckdb::Expression> MakeComparison(ExpressionType type) {
  return BoundComparisonExpression::Create(
      type, duckdb::make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0),
      duckdb::make_uniq<BoundConstantExpression>(Value("x")));
}

}

TEST_CASE("Only distinct-from comparisons name the distinct-from predicate",
          "[lance_distinct_from]") {
  for (const auto type :
       {ExpressionType::COMPARE_DISTINCT_FROM, ExpressionType::COMPARE_NOT_DISTINCT_FROM}) {
    const auto comparison = MakeComparison(type);
    REQUIRE(LanceComparisonIsDistinctFrom(*comparison));
    REQUIRE(LanceDistinctFromIsColumnConstant(*comparison));
  }
  for (const auto type : {ExpressionType::COMPARE_EQUAL, ExpressionType::COMPARE_NOTEQUAL,
                          ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_GREATERTHAN}) {
    const auto comparison = MakeComparison(type);
    REQUIRE_FALSE(LanceComparisonIsDistinctFrom(*comparison));
    REQUIRE_FALSE(LanceDistinctFromIsColumnConstant(*comparison));
  }
}

TEST_CASE("A distinct-from predicate needs a comparison expression", "[lance_distinct_from]") {
  const BoundConstantExpression constant(Value(1));
  REQUIRE_FALSE(LanceComparisonIsDistinctFrom(constant));
  REQUIRE_FALSE(LanceDistinctFromIsColumnConstant(constant));
}

TEST_CASE("A distinct-from predicate is classified by its operands", "[lance_distinct_from]") {
  const auto column = [] {
    return duckdb::make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0);
  };
  const auto other_column = [] {
    return duckdb::make_uniq<BoundColumnRefExpression>(
        LogicalType::INTEGER, ColumnBinding(duckdb::TableIndex(0), duckdb::ProjectionIndex(0)));
  };
  const auto constant = [] { return duckdb::make_uniq<BoundConstantExpression>(Value(1)); };

  for (const auto type :
       {ExpressionType::COMPARE_DISTINCT_FROM, ExpressionType::COMPARE_NOT_DISTINCT_FROM}) {
    const auto column_constant = BoundComparisonExpression::Create(type, column(), constant());
    const auto constant_column = BoundComparisonExpression::Create(type, constant(), column());
    const auto column_column = BoundComparisonExpression::Create(type, column(), other_column());

    REQUIRE(LanceComparisonIsDistinctFrom(*column_constant));
    REQUIRE(LanceDistinctFromIsColumnConstant(*column_constant));
    REQUIRE(LanceDistinctFromIsColumnConstant(*constant_column));
    REQUIRE_FALSE(LanceDistinctFromIsColumnConstant(*column_column));
  }
}
