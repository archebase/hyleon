#pragma once

#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/column_binding.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "hyleon/sql/functions/ai.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::ColumnBinding;
using duckdb::Expression;
using duckdb::idx_t;
using duckdb::InsertionOrderPreservingMap;
using duckdb::LogicalExtensionOperator;
using duckdb::PhysicalOperator;
using duckdb::PhysicalPlanGenerator;
using duckdb::ProjectionIndex;
using duckdb::unique_ptr;
using duckdb::vector;
using std::string;

class LogicalAIFilter : public LogicalExtensionOperator {
public:
  LogicalAIFilter(vector<unique_ptr<Expression>> expressions,
                  vector<ProjectionIndex> projection_map, idx_t estimated_cardinality);

  vector<ColumnBinding> GetColumnBindings() override {
    return MapBindings(children[0]->GetColumnBindings(), projection_map);
  }

  [[nodiscard]] bool SupportSerialization() const override {
    return false;
  }

  [[nodiscard]] string GetName() const override {
    return "AI_FILTER";
  }

  [[nodiscard]] string GetExtensionName() const override {
    return kAiExtensionName;
  }

  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override;
  PhysicalOperator& CreatePlan(ClientContext& context, PhysicalPlanGenerator& planner) override;

protected:
  void ResolveTypes() override;

private:
  vector<ProjectionIndex> projection_map;
};

}
