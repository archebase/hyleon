#pragma once

#include "duckdb/execution/physical_plan_generator.hpp"

namespace duckdb {
class LogicalDelete;
class PhysicalOperator;
}

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::LogicalDelete;
using duckdb::PhysicalOperator;
using duckdb::PhysicalPlanGenerator;

PhysicalOperator& PlanLanceDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalDelete& op, PhysicalOperator* prebuilt_child = nullptr);

}
