#pragma once

#include "duckdb/hyleon/functions/ai/ai_internal.hpp"

#include "duckdb/planner/operator/logical_extension_operator.hpp"
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;

namespace duckdb::hyleon::operators::ai {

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
