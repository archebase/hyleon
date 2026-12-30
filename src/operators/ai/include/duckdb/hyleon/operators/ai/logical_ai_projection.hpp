#pragma once

#include "duckdb/hyleon/functions/ai/ai_internal.hpp"

#include "duckdb/planner/operator/logical_extension_operator.hpp"
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;

namespace duckdb::hyleon::operators::ai {

class LogicalAIProjection : public LogicalExtensionOperator {
public:
  LogicalAIProjection(TableIndex table_index, vector<unique_ptr<Expression>> expressions,
                      idx_t estimated_cardinality);

  vector<ColumnBinding> GetColumnBindings() override {
    return GenerateColumnBindings(table_index, expressions.size());
  }

  [[nodiscard]] vector<TableIndex> GetTableIndex() const override {
    return {table_index};
  }

  [[nodiscard]] bool SupportSerialization() const override {
    return false;
  }

  [[nodiscard]] string GetName() const override {
    return "AI_PROJECTION";
  }

  [[nodiscard]] string GetExtensionName() const override {
    return kAiExtensionName;
  }

  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override;
  PhysicalOperator& CreatePlan(ClientContext& context, PhysicalPlanGenerator& planner) override;

protected:
  void ResolveTypes() override;

private:
  TableIndex table_index;
};

}
