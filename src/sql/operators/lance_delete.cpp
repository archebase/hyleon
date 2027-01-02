#include "duckdb.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <utility>
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/delete.hpp"
#include "hyleon/storage/transaction/insert.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::sql;

#include "hyleon/sql/operators/lance_delete.hpp"
#include "hyleon/sql/operators/lance_delete_by_row_ids.hpp"

namespace hyleon::storage {

namespace {

bool TryCollectDeleteFilterPredicates(LogicalOperator& node, vector<const Expression*>& out,
                                      string& out_error) {
  switch (node.type) {
    case LogicalOperatorType::LOGICAL_FILTER: {
      auto& filter = node.Cast<LogicalFilter>();
      for (auto& expr : filter.expressions) {
        out.push_back(expr.get());
      }

      break;
    }

    case LogicalOperatorType::LOGICAL_PROJECTION:
      break;
    case LogicalOperatorType::LOGICAL_GET:
      return true;
    default:
      out_error = "unsupported DELETE plan shape: " + node.GetName();
      return false;
  }

  if (node.children.size() != 1) {
    out_error = "unsupported DELETE plan: expected 1 child, got " + to_string(node.children.size());
    return false;
  }

  auto* child = node.children[0].get();
  if (child == nullptr) {
    out_error = "unsupported DELETE plan: null child operator";
    return false;
  }

  return TryCollectDeleteFilterPredicates(*child, out, out_error);
}

bool TryFindDeleteLogicalGet(LogicalOperator& node, LogicalGet*& out_get, string& out_error) {
  if (node.type == LogicalOperatorType::LOGICAL_GET) {
    auto& get = node.Cast<LogicalGet>();
    if (get.function.GetName() != "__lance_table_scan") {
      out_error = "unsupported DELETE plan: expected a Lance table scan, got " +
                  get.function.GetName().GetIdentifierName();
      return false;
    }

    out_get = &get;
    return true;
  }

  if (node.children.size() != 1) {
    out_error = "unsupported DELETE plan: expected 1 child, got " + to_string(node.children.size());
    return false;
  }

  auto* child = node.children[0].get();
  if (child == nullptr) {
    out_error = "unsupported DELETE plan: null child operator";
    return false;
  }

  return TryFindDeleteLogicalGet(*child, out_get, out_error);
}

bool TryBuildLanceDeleteFilterIR(LogicalDelete& op, string& out_filter_ir, string& out_error) {
  out_filter_ir.clear();
  out_error.clear();

  if (op.children.size() != 1) {
    out_error = "unsupported DELETE plan: expected 1 child, got " + to_string(op.children.size());
    return false;
  }

  auto* child = op.children[0].get();
  if (child == nullptr) {
    out_error = "unsupported DELETE plan: null child operator";
    return false;
  }

  LogicalGet* get = nullptr;
  if (!TryFindDeleteLogicalGet(*child, get, out_error)) {
    return false;
  }

  if (get == nullptr) {
    out_error = "unsupported DELETE plan: missing LogicalGet";
    return false;
  }

  vector<string> names;
  vector<LogicalType> types;
  names.reserve(op.table.GetColumns().PhysicalColumnCount());
  types.reserve(op.table.GetColumns().PhysicalColumnCount());
  for (const auto& col : op.table.GetColumns().Physical()) {
    names.push_back(col.Name().GetIdentifierName());
    types.push_back(col.Type());
  }

  vector<string> parts;

  vector<ColumnIndex> column_indexes = get->GetColumnIds();
  vector<idx_t> projection_ids;
  projection_ids.reserve(get->projection_ids.size());
  for (auto& projection_id : get->projection_ids) {
    projection_ids.push_back(projection_id.GetIndex());
  }

  TableFunctionInitInput const init_input(get->bind_data.get(), std::move(column_indexes),
                                          projection_ids, &get->table_filters);
  auto table_filters = BuildLanceTableFilterIRParts(names, types, init_input, false);
  parts = std::move(table_filters.parts);

  vector<const Expression*> predicates;
  if (!TryCollectDeleteFilterPredicates(*child, predicates, out_error)) {
    return false;
  }

  parts.reserve(parts.size() + predicates.size());
  for (const auto* predicate : predicates) {
    if (predicate == nullptr) {
      out_error = "unsupported DELETE plan: null predicate expression";
      return false;
    }

    string part;
    if (!TryBuildLanceExprFilterIR(*get, names, types, false, *predicate, part)) {
      out_error = "unsupported DELETE predicate for Lance: " + predicate->ToString();
      return false;
    }

    parts.push_back(std::move(part));
  }

  if (!TryEncodeLanceFilterIRMessage(parts, out_filter_ir)) {
    out_error = "failed to encode Lance filter IR for DELETE";
    return false;
  }

  return true;
}

}  // namespace

PhysicalOperator& PlanLanceDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalDelete& op, PhysicalOperator* prebuilt_child) {
  if (op.return_chunk) {
    throw NotImplementedException("Lance DELETE does not support RETURNING yet");
  }

  auto* lance_table = &RequireLanceTableEntry(op.table, "PlanLanceDelete");

  string filter_ir;
  string error;
  if (!TryBuildLanceDeleteFilterIR(op, filter_ir, error)) {
    if (auto* fallback = PlanLanceDeleteByRowIds(planner, op, *lance_table, prebuilt_child)) {
      return *fallback;
    }

    if (error.empty()) {
      error = "unsupported DELETE plan";
    }

    throw NotImplementedException(error);
  }

  auto& del = planner.Make<PhysicalLanceDelete>(op.types, *lance_table, std::move(filter_ir),
                                                op.estimated_cardinality);
  (void)context;
  return del;
}

}  // namespace hyleon::storage
