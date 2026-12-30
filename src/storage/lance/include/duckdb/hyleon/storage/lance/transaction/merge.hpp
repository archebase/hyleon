#pragma once

#include "duckdb.hpp"
namespace duckdb {
class LogicalMergeInto;
class PhysicalOperator;
class PhysicalPlanGenerator;
}

namespace duckdb::hyleon::storage::lance::transaction {

PhysicalOperator& PlanLanceMergeInto(ClientContext& context, PhysicalPlanGenerator& planner,
                                     LogicalMergeInto& op, PhysicalOperator& plan);

}
