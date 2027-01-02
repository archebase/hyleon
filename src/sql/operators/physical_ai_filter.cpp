#include "hyleon/sql/operators/physical_ai_filter.hpp"
#include <utility>

#include "hyleon/sql/operators/ai_physical_common.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "hyleon/sql/functions/ai_options.hpp"

using namespace ::duckdb;
using namespace hyleon::sql;

namespace hyleon::sql {

namespace {

class AIFilterState : public OperatorState {
public:
  AIFilterState(ExecutionContext& context, Expression& expression)
      : executor(context.client, expression), selection(STANDARD_VECTOR_SIZE) {}

  ExpressionExecutor executor;
  SelectionVector selection;
};

}  // namespace

PhysicalAIFilter::PhysicalAIFilter(PhysicalPlan& physical_plan, vector<LogicalType> types,
                                   vector<unique_ptr<Expression>> select_list,
                                   idx_t estimated_cardinality)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types),
                       estimated_cardinality) {
  D_ASSERT(!select_list.empty());
  if (select_list.size() == 1) {
    expression = std::move(select_list[0]);
    return;
  }

  auto conjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
  for (auto& expr : select_list) {
    conjunction->GetChildrenMutable().push_back(std::move(expr));
  }
  expression = std::move(conjunction);
}

unique_ptr<OperatorState> PhysicalAIFilter::GetOperatorState(ExecutionContext& context) const {
  return make_uniq<AIFilterState>(context, *expression);
}

OperatorResultType PhysicalAIFilter::Execute([[maybe_unused]] ExecutionContext& context,
                                             DataChunk& input, DataChunk& chunk,
                                             [[maybe_unused]] GlobalOperatorState& gstate,
                                             OperatorState& state_p) const {
  auto& state = state_p.Cast<AIFilterState>();
  auto result_count = state.executor.SelectExpression(input, state.selection);
  if (result_count == input.size()) {
    chunk.Reference(input);
  } else {
    chunk.Slice(input, state.selection, result_count);
  }
  return OperatorResultType::NEED_MORE_INPUT;
}

void PhysicalAIFilter::SetProviderFromContext(ClientContext& context) {
  ReadAIProviderNames(context, ai_secret, ai_model);
}

InsertionOrderPreservingMap<string> PhysicalAIFilter::ParamsToString() const {
  InsertionOrderPreservingMap<string> result;
  result["__expression__"] = expression->GetName().GetIdentifierName();
  result["ai_calls"] = expression->GetName().GetIdentifierName() + " request=per_row";
  result["ai_secret"] = ai_secret.empty() ? string("(default)") : ai_secret;
  result["ai_model"] = ai_model.empty() ? string("(from secret)") : ai_model;
  SetEstimatedCardinality(result, estimated_cardinality);
  return result;
}

}  // namespace hyleon::sql
