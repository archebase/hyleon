#include "detail/numeric_quotient.hpp"

#include <cstdint>
#include <duckdb/common/enums/expression_type.hpp>
#include <duckdb/common/helper.hpp>
#include <duckdb/common/identifier.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/unique_ptr.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/function/function.hpp>
#include <duckdb/function/scalar_function.hpp>
#include <utility>

#include "duckdb/common/exception.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"

namespace hyleon::pgwire {
namespace {

using Expr = duckdb::unique_ptr<duckdb::Expression>;
using Type = duckdb::LogicalType;
using Kind = duckdb::ExpressionType;

Expr Int(int32_t value) {
  return duckdb::make_uniq<duckdb::BoundConstantExpression>(duckdb::Value::INTEGER(value));
}

Expr Big(int64_t value) {
  return duckdb::make_uniq<duckdb::BoundConstantExpression>(duckdb::Value::BIGINT(value));
}

template <class... Children>
Expr Call(duckdb::ClientContext& context, const char* name, Children... arguments) {
  duckdb::vector<Expr> children;
  (children.push_back(std::move(arguments)), ...);
  return duckdb::BindBuiltinScalarExpression(context, duckdb::Identifier(name),
                                             std::move(children));
}

Expr Cast(duckdb::ClientContext& context, Expr input, const Type& type) {
  return duckdb::BoundCastExpression::AddCastToType(context, std::move(input), type);
}

Expr Compare(Kind kind, Expr left, Expr right) {
  return duckdb::BoundComparisonExpression::Create(kind, std::move(left), std::move(right));
}

Expr IsNull(Expr input) {
  auto result =
      duckdb::make_uniq<duckdb::BoundOperatorExpression>(Kind::OPERATOR_IS_NULL, Type::BOOLEAN);
  result->GetChildrenMutable().push_back(std::move(input));
  return result;
}

bool Integral(const Type& type) {
  switch (type.id()) {
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::BIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
      return true;
    case duckdb::LogicalTypeId::DECIMAL:
      return duckdb::DecimalType::GetScale(type) == 0;
    default:
      return false;
  }
}

Expr BaseWeight(duckdb::ClientContext& context, const duckdb::Expression& value, bool leading) {
  auto result =
      duckdb::make_uniq<duckdb::BoundCaseExpression>(leading ? Type::BIGINT : Type::INTEGER);
  for (const auto& band : kIntegerWeightBands) {
    auto when = Compare(Kind::COMPARE_GREATERTHANOREQUALTO, Call(context, "abs", value.Copy()),
                        Big(band.power));
    auto then = leading ? Call(context, "//", Call(context, "abs", value.Copy()), Big(band.power))
                        : Int(band.weight);
    result->CaseChecksMutable().push_back({std::move(when), std::move(then)});
  }
  result->ElseMutable() = leading ? Call(context, "abs", value.Copy()) : Int(0);
  return result;
}

void Resolve(duckdb::ResolveScalarFunctionTypesInput& input) {
  const auto scale = input.GetNonNullConstant(2).GetValue<int32_t>();
  if (scale < 0 || scale > 38) {
    throw duckdb::InvalidInputException("PG integral quotient literal scale is outside 0..38");
  }
  auto& function = input.GetBoundFunction();
  function.GetArguments()[0] = input.GetArgumentType(0);
  function.GetArguments()[1] = input.GetArgumentType(1);
  if (Integral(input.GetArgumentType(0)) && Integral(input.GetArgumentType(1))) {
    function.SetReturnType(Type::DECIMAL(38, 20));
  } else {
    auto native = Call(input.GetClientContext(), "/", input.GetArgument(0).Copy(),
                       input.GetArgument(1).Copy());
    function.SetReturnType(native->GetReturnType());
  }
}

Expr Bind(duckdb::FunctionBindExpressionInput& input) {
  auto& context = input.context;
  if (!Integral(input.children[0]->GetReturnType()) ||
      !Integral(input.children[1]->GetReturnType())) {
    return Call(context, "/", std::move(input.children[0]), std::move(input.children[1]));
  }
  const int minimum_scale =
      duckdb::ExpressionExecutor::EvaluateScalar(context, *input.children[2]).GetValue<int32_t>();
  auto numerator = Cast(context, Cast(context, std::move(input.children[0]), Type::DECIMAL(18, 0)),
                        Type::BIGINT);
  auto denominator = Cast(
      context, Cast(context, std::move(input.children[1]), Type::DECIMAL(18, 0)), Type::BIGINT);
  const auto output_type = Type::DECIMAL(38, 20);
  auto leading = duckdb::make_uniq<duckdb::BoundCaseExpression>(
      Compare(Kind::COMPARE_LESSTHANOREQUALTO, BaseWeight(context, *numerator, true),
              BaseWeight(context, *denominator, true)),
      Int(1), Int(0));
  auto weight = Call(context, "-",
                     Call(context, "-", BaseWeight(context, *numerator, false),
                          BaseWeight(context, *denominator, false)),
                     std::move(leading));
  auto result = duckdb::make_uniq<duckdb::BoundCaseExpression>(output_type);
  auto either_null = duckdb::make_uniq<duckdb::BoundConjunctionExpression>(
      Kind::CONJUNCTION_OR, IsNull(numerator->Copy()), IsNull(denominator->Copy()));
  result->CaseChecksMutable().push_back(
      {std::move(either_null),
       duckdb::make_uniq<duckdb::BoundConstantExpression>(duckdb::Value(output_type))});
  auto error = [&](const char* message) {
    return Cast(context,
                Call(context, "error",
                     duckdb::make_uniq<duckdb::BoundConstantExpression>(duckdb::Value(message))),
                output_type);
  };
  result->CaseChecksMutable().push_back(
      {Compare(Kind::COMPARE_EQUAL, denominator->Copy(), Big(0)), error("division by zero")});
  result->CaseChecksMutable().push_back({Compare(Kind::COMPARE_EQUAL, numerator->Copy(), Big(0)),
                                         Cast(context, Big(0), output_type)});
  for (const auto& step : IntegerQuotientScaleSteps(minimum_scale, kIntegerQuotientDefaultScale)) {
    auto quotient = Call(
        context, "decimal_division",
        Cast(context, numerator->Copy(), Type::DECIMAL(static_cast<uint8_t>(38 - step.scale), 0)),
        Cast(context, denominator->Copy(), Type::DECIMAL(18, 0)), Int(step.scale));
    result->CaseChecksMutable().push_back(
        {Compare(Kind::COMPARE_EQUAL, weight->Copy(), Int(step.weight)),
         Cast(context, std::move(quotient), output_type)});
  }
  result->ElseMutable() =
      error("PG integral quotient exceeds the verified 18-digit/20-scale range");
  return result;
}

}

duckdb::ScalarFunction IntegralSumQuotientFunction() {
  duckdb::ScalarFunction function(duckdb::Identifier("__hyleon_sum_numeric_quotient"),
                                  {Type::ANY, Type::ANY, Type::INTEGER}, Type::DECIMAL(38, 20),
                                  duckdb::ScalarFunction::NopFunction);
  function.SetResolveTypesCallback(Resolve);
  function.SetBindExpressionCallback(Bind);
  function.SetNullHandling(duckdb::FunctionNullHandling::SPECIAL_HANDLING);
  return function;
}

}
