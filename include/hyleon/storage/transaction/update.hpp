#pragma once

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/execution/physical_operator.hpp"

namespace duckdb {
class LogicalUpdate;
class PhysicalPlanGenerator;
}

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::LogicalUpdate;
using duckdb::PhysicalOperator;
using duckdb::PhysicalPlanGenerator;

PhysicalOperator& PlanLanceUpdateOverwrite(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalUpdate& op);

}
