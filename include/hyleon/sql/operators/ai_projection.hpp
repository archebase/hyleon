#pragma once

#include "duckdb/common/types/vector.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace hyleon::sql {

using duckdb::BoundFunctionExpression;
using duckdb::ClientContext;
using duckdb::DataChunk;
using duckdb::ExecutionContext;
using duckdb::Expression;
using duckdb::GlobalOperatorState;
using duckdb::idx_t;
using duckdb::InsertionOrderPreservingMap;
using duckdb::LogicalType;
using duckdb::OperatorResultType;
using duckdb::OperatorState;
using duckdb::PhysicalOperator;
using duckdb::PhysicalPlan;
using duckdb::unique_ptr;
using duckdb::Vector;
using duckdb::vector;
using std::string;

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
