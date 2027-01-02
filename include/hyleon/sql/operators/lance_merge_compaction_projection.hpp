#pragma once

#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/expression.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/scan/lance_scan_bind_data.hpp"
#include "storage/transaction/merge_internal.hpp"

namespace hyleon::storage {

class LanceMergeMemWalCompactionProjection final : public PhysicalProjection {
public:
  LanceMergeMemWalCompactionProjection(
      PhysicalPlan& physical_plan, vector<LogicalType> types,
      vector<unique_ptr<Expression>> select_list_p, idx_t estimated_cardinality,
      shared_ptr<LanceMergeMemWalCompactionState> compaction_state_p)
      : PhysicalProjection(physical_plan, std::move(types), std::move(select_list_p),
                           estimated_cardinality),
        compaction_state(std::move(compaction_state_p)) {}

  unique_ptr<GlobalOperatorState> GetGlobalOperatorState(ClientContext& context) const override {
    if (compaction_state) {
      compaction_state->Authorize(context);
      compaction_state->EnsureCompacted(context);
    }
    return PhysicalOperator::GetGlobalOperatorState(context);
  }

private:
  shared_ptr<LanceMergeMemWalCompactionState> compaction_state;
};

PhysicalOperator& WrapTargetTableScans(
    PhysicalOperator& op, PhysicalPlanGenerator& planner, LanceTableEntry& table,
    const shared_ptr<LanceMergeMemWalCompactionState>& compaction_state);

}  // namespace hyleon::storage
