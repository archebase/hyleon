#include "hyleon/sql/operators/logical_lance_exec.hpp"
#include <utility>

#include "duckdb/common/string_util.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

using namespace ::duckdb;

namespace hyleon::sql {

LogicalLanceExec::LogicalLanceExec(LogicalLanceExecBindings bindings,
                                   vector<LogicalType> output_types,
                                   unique_ptr<LogicalOperator> child_get)
    : group_index_(bindings.group_index),
      aggregate_index_(bindings.aggregate_index),
      group_count_(bindings.group_count),
      output_types_(std::move(output_types)) {
  if (child_get) {
    children.push_back(std::move(child_get));
  }
}

PhysicalOperator& LogicalLanceExec::CreatePlan([[maybe_unused]] ClientContext& context,
                                               PhysicalPlanGenerator& planner) {
  D_ASSERT(children.size() == 1);
  return planner.CreatePlan(*children[0]);
}

vector<ColumnBinding> LogicalLanceExec::GetColumnBindings() {
  vector<ColumnBinding> bindings;
  bindings.reserve(output_types_.size());
  for (idx_t i = 0; i < output_types_.size(); i++) {
    if (i < group_count_) {
      bindings.emplace_back(group_index_, ProjectionIndex(i));
    } else {
      bindings.emplace_back(aggregate_index_, ProjectionIndex(i - group_count_));
    }
  }
  return bindings;
}

vector<TableIndex> LogicalLanceExec::GetTableIndex() const {
  if (group_count_ == 0) {
    return vector<TableIndex>{aggregate_index_};
  }
  return vector<TableIndex>{group_index_, aggregate_index_};
}

string LogicalLanceExec::GetName() const {
  return "__LANCE_EXEC";
}

InsertionOrderPreservingMap<string> LogicalLanceExec::ParamsToString() const {
  InsertionOrderPreservingMap<string> result;
  SetParamsEstimatedCardinality(result);
  return result;
}

string LogicalLanceExec::GetExtensionName() const {
  return "lance";
}

void LogicalLanceExec::ResolveTypes() {
  types = output_types_;
}

}  // namespace hyleon::sql
