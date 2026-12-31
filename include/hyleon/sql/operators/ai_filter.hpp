#pragma once

#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/planner/expression.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

class PhysicalAIFilter : public PhysicalOperator {
public:
  PhysicalAIFilter(PhysicalPlan& physical_plan, vector<LogicalType> types,
                   vector<unique_ptr<Expression>> select_list, idx_t estimated_cardinality);

  [[nodiscard]] string GetName() const override {
    return "AI_FILTER";
  }

  unique_ptr<OperatorState> GetOperatorState(ExecutionContext& context) const override;
  OperatorResultType Execute(ExecutionContext& context, DataChunk& input, DataChunk& chunk,
                             GlobalOperatorState& gstate, OperatorState& state) const override;
  [[nodiscard]] bool ParallelOperator() const override {
    return true;
  }

  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override;

  void SetProviderFromContext(ClientContext& context);

private:
  unique_ptr<Expression> expression;
  string ai_secret;
  string ai_model;
};

}
