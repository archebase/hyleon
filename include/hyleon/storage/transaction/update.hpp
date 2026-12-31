#pragma once

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/execution/physical_operator.hpp"
namespace duckdb {
class LogicalUpdate;
class PhysicalPlanGenerator;
}

namespace hyleon::storage {
using namespace ::duckdb;

PhysicalOperator& PlanLanceUpdateOverwrite(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalUpdate& op);

}
