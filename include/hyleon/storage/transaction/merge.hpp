#pragma once

#include "duckdb.hpp"
namespace duckdb {
class LogicalMergeInto;
class PhysicalOperator;
class PhysicalPlanGenerator;
}

namespace hyleon::storage {
using namespace ::duckdb;

PhysicalOperator& PlanLanceMergeInto(ClientContext& context, PhysicalPlanGenerator& planner,
                                     LogicalMergeInto& op, PhysicalOperator& plan);

}
