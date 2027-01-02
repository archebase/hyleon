#include "hyleon/sql/operators/logical_ai_filter.hpp"
#include <utility>

#include "hyleon/sql/operators/ai_physical_common.hpp"
#include "hyleon/sql/operators/physical_ai_filter.hpp"

#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

using namespace ::duckdb;

namespace hyleon::sql {

LogicalAIFilter::LogicalAIFilter(vector<unique_ptr<Expression>> expressions,
                                 vector<ProjectionIndex> projection_map,
                                 idx_t estimated_cardinality)
    : LogicalExtensionOperator(std::move(expressions)), projection_map(std::move(projection_map)) {
  SetEstimatedCardinality(estimated_cardinality);
}

InsertionOrderPreservingMap<string> LogicalAIFilter::ParamsToString() const {
  InsertionOrderPreservingMap<string> result;
  string filters;
  for (idx_t i = 0; i < expressions.size(); i++) {
    if (i > 0) {
      filters += "\n";
    }
    filters += expressions[i]->GetName().GetIdentifierName();
  }
  result["__filters__"] = filters;
  SetParamsEstimatedCardinality(result);
  return result;
}

PhysicalOperator& LogicalAIFilter::CreatePlan(ClientContext& context,
                                              PhysicalPlanGenerator& planner) {
  reference<PhysicalOperator> plan = planner.CreatePlan(*children[0]);
  if (!expressions.empty()) {
    auto& filter = planner.Make<PhysicalAIFilter>(plan.get().GetTypes(), std::move(expressions),
                                                  estimated_cardinality);
    filter.Cast<PhysicalAIFilter>().SetProviderFromContext(context);
    filter.children.push_back(plan);
    plan = filter;
  }

  if (!projection_map.empty()) {
    vector<unique_ptr<Expression>> select_list;
    for (idx_t i = 0; i < projection_map.size(); i++) {
      select_list.push_back(make_uniq<BoundReferenceExpression>(types[i], projection_map[i]));
    }
    auto& projection =
        planner.Make<PhysicalProjection>(types, std::move(select_list), estimated_cardinality);
    projection.children.push_back(plan);
    plan = projection;
  }
  return plan;
}

void LogicalAIFilter::ResolveTypes() {
  types = MapTypes(children[0]->types, projection_map);
}

}  // namespace hyleon::sql
