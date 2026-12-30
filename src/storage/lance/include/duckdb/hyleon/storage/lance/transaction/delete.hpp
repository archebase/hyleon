#pragma once

#include "duckdb/execution/physical_plan_generator.hpp"
namespace duckdb {
class LogicalDelete;
class PhysicalOperator;
}

namespace duckdb::hyleon::storage::lance::transaction {

PhysicalOperator& PlanLanceDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalDelete& op, PhysicalOperator* prebuilt_child = nullptr);

}
