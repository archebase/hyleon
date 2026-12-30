#include "duckdb/hyleon/operators/ai/logical_ai_projection.hpp"
#include <utility>

#include "duckdb/hyleon/operators/ai/ai_projection.hpp"

#include "duckdb/execution/physical_plan_generator.hpp"

namespace duckdb::hyleon::operators::ai {

LogicalAIProjection::LogicalAIProjection(TableIndex table_index,
                                         vector<unique_ptr<Expression>> expressions,
                                         idx_t estimated_cardinality)
    : LogicalExtensionOperator(std::move(expressions)), table_index(table_index) {
  SetEstimatedCardinality(estimated_cardinality);
}

InsertionOrderPreservingMap<string> LogicalAIProjection::ParamsToString() const {
  InsertionOrderPreservingMap<string> result;
  string projections;
  idx_t ai_count = 0;
  for (idx_t i = 0; i < expressions.size(); i++) {
    if (i > 0) {
      projections += "\n";
    }
    projections += expressions[i]->GetName().GetIdentifierName();
    if (expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
      ai_count++;
    }
  }
  result["__projections__"] = projections;
  result["ai_eval_count"] = to_string(ai_count);
  SetParamsEstimatedCardinality(result);
  return result;
}

PhysicalOperator& LogicalAIProjection::CreatePlan(ClientContext& context,
                                                  PhysicalPlanGenerator& planner) {
  auto& child = planner.CreatePlan(*children[0]);
  auto& projection =
      planner.Make<PhysicalAIProjection>(types, std::move(expressions), estimated_cardinality);
  projection.Cast<PhysicalAIProjection>().SetProviderFromContext(context);
  projection.children.push_back(child);
  return projection;
}

void LogicalAIProjection::ResolveTypes() {
  types.clear();
  types.reserve(expressions.size());
  for (auto& expression : expressions) {
    types.push_back(expression->GetReturnType());
  }
}

}
