#include "duckdb.hpp"

#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/planner/expression/bound_default_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/transaction/transaction.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge_internal.hpp"

#include <algorithm>
#include <utility>

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::transaction {

namespace {
vector<unique_ptr<Expression>> BuildMergeUpdateExpressions(LogicalMergeInto& op,
                                                           BoundMergeIntoAction& action) {
  if (action.columns.size() != action.expressions.size()) {
    throw InternalException(
        "Lance MERGE UPDATE action columns/expressions "
        "size mismatch");
  }

  vector<unique_ptr<Expression>> result;
  result.reserve(action.expressions.size());

  for (idx_t i = 0; i < action.expressions.size(); i++) {
    if (!action.expressions[i]) {
      throw InternalException("Lance MERGE UPDATE action has null expression");
    }

    if (action.expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_DEFAULT ||
        action.expressions[i]->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
      const auto& target_col = op.table.GetColumns().GetColumn(action.columns[i]);
      auto storage_idx = target_col.StorageOid();
      if (storage_idx >= op.bound_defaults.size() || !op.bound_defaults[storage_idx]) {
        throw InternalException(
            "Lance MERGE UPDATE default expression is missing for target "
            "column");
      }
      result.push_back(op.bound_defaults[storage_idx]->Copy());
    } else {
      result.push_back(std::move(action.expressions[i]));
    }
  }

  return result;
}

vector<unique_ptr<Expression>> BuildMergeInsertExpressions(LogicalMergeInto& op,
                                                           BoundMergeIntoAction& action) {
  if (action.column_index_map.empty()) {
    return std::move(action.expressions);
  }

  vector<unique_ptr<Expression>> result;
  result.reserve(op.table.GetColumns().PhysicalColumnCount());

  for (const auto& col : op.table.GetColumns().Physical()) {
    auto mapped_index = action.column_index_map[col.Physical()];
    if (mapped_index == DConstants::INVALID_INDEX) {
      auto storage_idx = col.StorageOid();
      if (storage_idx >= op.bound_defaults.size() || !op.bound_defaults[storage_idx]) {
        throw InternalException(
            "Lance MERGE INSERT default expression is missing for target "
            "column");
      }
      result.push_back(op.bound_defaults[storage_idx]->Copy());
    } else {
      if (mapped_index >= action.expressions.size() || !action.expressions[mapped_index]) {
        throw InternalException("Lance MERGE INSERT action expression index is out of range");
      }
      result.push_back(std::move(action.expressions[mapped_index]));
    }
  }

  return result;
}

map<MergeActionCondition, vector<unique_ptr<LanceMergeAction>>> BuildMergePlannedActions(
    LogicalMergeInto& op) {
  map<MergeActionCondition, vector<unique_ptr<LanceMergeAction>>> planned_actions;

  for (auto& entry : op.actions) {
    vector<unique_ptr<LanceMergeAction>> actions_for_condition;
    for (auto& bound_action : entry.second) {
      if (!bound_action) {
        throw InternalException("Lance MERGE found null bound action");
      }

      auto action = make_uniq<LanceMergeAction>();
      action->action_type = bound_action->action_type;
      action->condition = std::move(bound_action->condition);

      switch (bound_action->action_type) {
        case MergeActionType::MERGE_UPDATE: {
          action->expressions = BuildMergeUpdateExpressions(op, *bound_action);
          action->update_columns = std::move(bound_action->columns);
          break;
        }
        case MergeActionType::MERGE_INSERT:
          action->expressions = BuildMergeInsertExpressions(op, *bound_action);
          break;
        case MergeActionType::MERGE_ERROR:
          action->expressions = std::move(bound_action->expressions);
          break;
        case MergeActionType::MERGE_DELETE:
        case MergeActionType::MERGE_DO_NOTHING:
          break;
        default:
          throw InternalException("Unsupported Lance MERGE action type");
      }

      actions_for_condition.push_back(std::move(action));
    }
    planned_actions.emplace(entry.first, std::move(actions_for_condition));
  }
  return planned_actions;
}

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

LanceScanBindData* FindTargetScanBindData(PhysicalOperator& op, LanceTableEntry& table) {
  if (op.type != PhysicalOperatorType::TABLE_SCAN) {
    return nullptr;
  }
  auto& scan = op.Cast<PhysicalTableScan>();
  auto* bind = dynamic_cast<LanceScanBindData*>(scan.bind_data.get());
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

PhysicalOperator& WrapTargetTableScans(
    PhysicalOperator& op, PhysicalPlanGenerator& planner, LanceTableEntry& table,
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
      child = reference<PhysicalOperator>(wrapped);
    }
  }
  return op;
}
}

PhysicalOperator& PlanLanceMergeInto(ClientContext& context, PhysicalPlanGenerator& planner,
                                     LogicalMergeInto& op, PhysicalOperator& plan) {
  auto* lance_table = &RequireLanceTableEntry(op.table, "PlanLanceMergeInto");
  RefuseCoercedColumnWrite(*lance_table, "MERGE INTO");

  LanceSingleChildOperator(op, "Lance MERGE expects a child plan");

  auto planned_actions = BuildMergePlannedActions(op);

  vector<unique_ptr<LanceMergeAction>> flat_actions;
  vector<LanceMergeActionRange> action_ranges;

  map<MergeActionCondition, LanceMergeActionRange> ranges;
  for (auto& entry : planned_actions) {
    LanceMergeActionRange range;
    range.condition = entry.first;
    range.start = flat_actions.size();
    for (auto& action : entry.second) {
      flat_actions.push_back(std::move(action));
    }
    range.end = flat_actions.size();
    ranges.emplace(entry.first, range);
  }

  vector<MergeActionCondition> const match_actions = {
      MergeActionCondition::WHEN_MATCHED,
      MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET,
      MergeActionCondition::WHEN_NOT_MATCHED_BY_SOURCE,
  };
  for (auto condition : match_actions) {
    auto it = ranges.find(condition);
    LanceMergeActionRange range;
    if (it != ranges.end()) {
      range = it->second;
    }
    range.condition = condition;
    action_ranges.push_back(range);
  }

  vector<string> table_column_names;
  vector<LogicalType> table_column_types;
  table_column_names.reserve(op.table.GetColumns().PhysicalColumnCount());
  table_column_types.reserve(op.table.GetColumns().PhysicalColumnCount());
  for (const auto& col : op.table.GetColumns().Physical()) {
    table_column_names.push_back(col.Name().GetIdentifierName());
    table_column_types.push_back(col.Type());
  }

  vector<string> required_privileges;
  for (const auto& action : flat_actions) {
    string privilege;
    switch (action->action_type) {
      case MergeActionType::MERGE_INSERT:
        privilege = "INSERT";
        break;
      case MergeActionType::MERGE_UPDATE:
        privilege = "UPDATE";
        break;
      case MergeActionType::MERGE_DELETE:
        privilege = "DELETE";
        break;
      default:
        break;
    }
    if (!privilege.empty() && std::find(required_privileges.begin(), required_privileges.end(),
                                        privilege) == required_privileges.end()) {
      required_privileges.push_back(std::move(privilege));
    }
  }

  auto compaction_state =
      make_shared_ptr<LanceMergeMemWalCompactionState>(*lance_table, required_privileges);
  auto& wrapped_plan = WrapTargetTableScans(plan, planner, *lance_table, compaction_state);
  auto& merge = planner.Make<PhysicalLanceMergeInto>(
      op.types, *lance_table, std::move(table_column_names), std::move(table_column_types),
      std::move(flat_actions), std::move(required_privileges), std::move(action_ranges),
      op.row_id_start, op.source_marker, op.return_chunk, op.estimated_cardinality,
      std::move(compaction_state));
  merge.children.push_back(wrapped_plan);
  (void)context;
  return merge;
}

}
