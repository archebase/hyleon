#pragma once

#include <string>
#include <utility>
#include <vector>

#include "hyleon/dag/v1/plan.pb.h"

namespace hyleon::dag {

// Renders the stage DAG and one operator tree per stage using the EXPLAIN
// layout: stage_dag, stage_1_operator_tree, ...
std::vector<std::pair<std::string, std::string>> RenderDistributedPlan(
    const v1::DistributedPlan& plan);

std::string RenderStageOperatorTree(const v1::PlanFragment& stage);

}  // namespace hyleon::dag
