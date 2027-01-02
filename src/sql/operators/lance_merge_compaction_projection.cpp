#include "hyleon/sql/operators/lance_merge_compaction_projection.hpp"
#include <utility>
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/scan/lance_scan_bind_data.hpp"
#include "storage/transaction/merge_internal.hpp"

using namespace ::duckdb;

namespace hyleon::storage {

hyleon::sql::LanceScanBindData* FindTargetScanBindData(duckdb::PhysicalOperator& op,
                                                       LanceTableEntry& table) {
  if (op.type != PhysicalOperatorType::TABLE_SCAN) {
    return nullptr;
  }
  auto& scan = op.Cast<PhysicalTableScan>();
  auto* bind = dynamic_cast<hyleon::sql::LanceScanBindData*>(scan.bind_data.get());
  if (bind == nullptr) {
    return nullptr;
  }
  if (bind->table_entry == &table) {
    return bind;
  }
  if (bind->table_entry == nullptr && bind->file_path == table.DatasetUri()) {
    return bind;
  }
  return nullptr;
}

duckdb::PhysicalOperator& WrapTargetTableScans(
    duckdb::PhysicalOperator& op, duckdb::PhysicalPlanGenerator& planner, LanceTableEntry& table,
    const shared_ptr<LanceMergeMemWalCompactionState>& compaction_state) {
  if (auto* bind = FindTargetScanBindData(op, table); bind != nullptr) {
    compaction_state->AddTargetScan(*bind);
    vector<unique_ptr<Expression>> select_list;
    select_list.reserve(op.types.size());
    for (idx_t i = 0; i < op.types.size(); i++) {
      select_list.push_back(make_uniq<BoundReferenceExpression>(op.types[i], i));
    }
    auto& wrapper = planner.Make<LanceMergeMemWalCompactionProjection>(
        op.types, std::move(select_list), op.estimated_cardinality, compaction_state);
    wrapper.children.push_back(op);
    return wrapper;
  }
  for (auto& child : op.children) {
    auto& wrapped = WrapTargetTableScans(child.get(), planner, table, compaction_state);
    if (&wrapped != &child.get()) {
      child = reference<duckdb::PhysicalOperator>(wrapped);
    }
  }
  return op;
}
}  // namespace hyleon::storage
