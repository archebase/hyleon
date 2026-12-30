#pragma once

#include "duckdb/hyleon/functions/ai/ai_internal.hpp"

#include "duckdb/execution/physical_operator.hpp"
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;

namespace duckdb::hyleon::operators::ai {

class PhysicalAIProjection : public PhysicalOperator {
public:
  PhysicalAIProjection(PhysicalPlan& physical_plan, vector<LogicalType> types,
                       vector<unique_ptr<Expression>> expressions, idx_t estimated_cardinality);

  [[nodiscard]] string GetName() const override {
    return "AI_PROJECTION";
  }

  OperatorResultType Execute(ExecutionContext& context, DataChunk& input, DataChunk& chunk,
                             GlobalOperatorState& gstate, OperatorState& state) const override;
  [[nodiscard]] bool ParallelOperator() const override {
    return true;
  }

  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override;

  void SetProviderFromContext(ClientContext& context);

private:
  vector<unique_ptr<Expression>> expressions;
  string ai_secret;
  string ai_model;

  static void ExecuteAIOutput(ClientContext& context, DataChunk& input,
                              const BoundFunctionExpression& function, Vector& result);
};

}
