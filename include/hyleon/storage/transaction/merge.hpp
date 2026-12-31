#pragma once

#include "duckdb.hpp"

namespace duckdb {
class LogicalMergeInto;
class PhysicalOperator;
class PhysicalPlanGenerator;
}

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::LogicalMergeInto;
using duckdb::PhysicalOperator;
using duckdb::PhysicalPlanGenerator;

PhysicalOperator& PlanLanceMergeInto(ClientContext& context, PhysicalPlanGenerator& planner,
                                     LogicalMergeInto& op, PhysicalOperator& plan);

}
