#pragma once

#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

struct LogicalLanceExecBindings {
  TableIndex group_index;
  TableIndex aggregate_index;
  idx_t group_count = 0;
};

class LogicalLanceExec final : public LogicalExtensionOperator {
public:
  LogicalLanceExec(LogicalLanceExecBindings bindings, vector<LogicalType> output_types,
                   unique_ptr<LogicalOperator> child_get);

  PhysicalOperator& CreatePlan(ClientContext& context, PhysicalPlanGenerator& planner) override;

  vector<ColumnBinding> GetColumnBindings() override;
  [[nodiscard]] vector<TableIndex> GetTableIndex() const override;

  [[nodiscard]] string GetName() const override;
  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override;

  [[nodiscard]] string GetExtensionName() const override;

protected:
  void ResolveTypes() override;

private:
  TableIndex group_index_;
  TableIndex aggregate_index_;
  idx_t group_count_;
  vector<LogicalType> output_types_;
};

}
