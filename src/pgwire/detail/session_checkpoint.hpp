#pragma once

#include <duckdb.h>
#include "hyleon/pgwire/session.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <duckdb/catalog/catalog_entry.hpp>
#include <duckdb/common/enums/catalog_type.hpp>
#include <duckdb/common/enums/on_entry_not_found.hpp>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/exception.hpp>
#include <duckdb/common/optional_ptr.hpp>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/client_data.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/main/prepared_statement_data.hpp>
#include <duckdb/parser/constraint.hpp>
#include <duckdb/parser/qualified_name.hpp>
#include <duckdb/transaction/meta_transaction.hpp>
#include <exception>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../detail/command_tag.hpp"
#include "../detail/sql_escapes.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/execution/operator/helper/physical_prepare.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/copy_query_node.hpp"
#include "duckdb/parser/query_node/cte_node.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/statement_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/pragma_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/identifier_char.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/scram.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
#include "hyleon/pgwire/statement_text.hpp"
#include "hyleon/pgwire/types.hpp"
#include "hyleon/pgwire/values.hpp"

namespace hyleon::pgwire {

using namespace ::hyleon::common;

inline bool IsCheckpointFunction(std::string_view name) {
  return EqualFold(name, "checkpoint") || EqualFold(name, "force_checkpoint");
}

inline bool FunctionExpressionIsCheckpoint(const duckdb::ParsedExpression& expression) {
  if (expression.GetExpressionClass() != duckdb::ExpressionClass::FUNCTION) {
    return false;
  }
  const auto& function = expression.Cast<duckdb::FunctionExpression>();
  return IsCheckpointFunction(function.GetQualifiedName().Name().GetIdentifierName());
}

bool QueryNodeRunsCheckpoint(const duckdb::QueryNode& node);

bool RunsCheckpointMaintenance(const duckdb::SQLStatement& statement);

inline bool ExpressionRunsCheckpoint(const duckdb::ParsedExpression& expression) {
  if (expression.GetExpressionClass() == duckdb::ExpressionClass::SUBQUERY) {
    const auto& subquery = expression.Cast<duckdb::SubqueryExpression>();
    if (subquery.Subquery() != nullptr && subquery.Subquery()->node != nullptr &&
        QueryNodeRunsCheckpoint(*subquery.Subquery()->node)) {
      return true;
    }
  }
  std::vector<const duckdb::ParsedExpression*> children;
  for (const auto& child : expression.Children()) {
    children.push_back(&child);
  }
  return std::ranges::any_of(children,
                             [](const auto* child) { return ExpressionRunsCheckpoint(*child); });
}

inline bool ExpressionsRunCheckpoint(
    const duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>>& expressions) {
  return std::ranges::any_of(expressions, [](const auto& expression) {
    return expression != nullptr && ExpressionRunsCheckpoint(*expression);
  });
}

inline bool UpdateSetInfoRunsCheckpoint(const duckdb::UpdateSetInfo* info) {
  return info != nullptr &&
         ((info->condition != nullptr && ExpressionRunsCheckpoint(*info->condition)) ||
          ExpressionsRunCheckpoint(info->expressions));
}

inline bool TableRefRunsCheckpoint(const duckdb::TableRef& ref) {
  switch (ref.type) {
    case duckdb::TableReferenceType::TABLE_FUNCTION: {
      const auto& table_function = ref.Cast<duckdb::TableFunctionRef>();
      return table_function.function != nullptr &&
             FunctionExpressionIsCheckpoint(*table_function.function);
    }
    case duckdb::TableReferenceType::JOIN: {
      const auto& join = ref.Cast<duckdb::JoinRef>();
      return (join.left != nullptr && TableRefRunsCheckpoint(*join.left)) ||
             (join.right != nullptr && TableRefRunsCheckpoint(*join.right)) ||
             (join.condition != nullptr && ExpressionRunsCheckpoint(*join.condition)) ||
             (join.ranking_expression != nullptr &&
              ExpressionRunsCheckpoint(*join.ranking_expression)) ||
             ExpressionsRunCheckpoint(join.duplicate_eliminated_columns);
    }
    case duckdb::TableReferenceType::SUBQUERY: {
      const auto& subquery = ref.Cast<duckdb::SubqueryRef>();
      return subquery.subquery != nullptr && subquery.subquery->node != nullptr &&
             QueryNodeRunsCheckpoint(*subquery.subquery->node);
    }
    case duckdb::TableReferenceType::PIVOT: {
      const auto& pivot = ref.Cast<duckdb::PivotRef>();
      if (pivot.source != nullptr && TableRefRunsCheckpoint(*pivot.source)) {
        return true;
      }
      if (ExpressionsRunCheckpoint(pivot.aggregates)) {
        return true;
      }
      return std::ranges::any_of(pivot.pivots, [](const auto& column) {
        return ExpressionsRunCheckpoint(column.pivot_expressions) ||
               (column.subquery != nullptr && QueryNodeRunsCheckpoint(*column.subquery));
      });
    }
    case duckdb::TableReferenceType::EXPRESSION_LIST: {
      const auto& list = ref.Cast<duckdb::ExpressionListRef>();
      return std::ranges::any_of(list.values,
                                 [](const auto& row) { return ExpressionsRunCheckpoint(row); });
    }
    case duckdb::TableReferenceType::SHOW_REF: {
      const auto& show = ref.Cast<duckdb::ShowRef>();
      return show.query != nullptr && QueryNodeRunsCheckpoint(*show.query);
    }
    default:
      return false;
  }
}

inline bool ModifiersRunCheckpoint(const duckdb::QueryNode& node) {
  for (const auto& modifier : node.modifiers) {
    if (modifier == nullptr) {
      continue;
    }
    switch (modifier->type) {
      case duckdb::ResultModifierType::LIMIT_MODIFIER: {
        const auto& limit = modifier->Cast<duckdb::LimitModifier>();
        if ((limit.limit != nullptr && ExpressionRunsCheckpoint(*limit.limit)) ||
            (limit.offset != nullptr && ExpressionRunsCheckpoint(*limit.offset))) {
          return true;
        }
        break;
      }
      case duckdb::ResultModifierType::ORDER_MODIFIER: {
        const auto& order = modifier->Cast<duckdb::OrderModifier>();
        if (std::ranges::any_of(order.orders, [](const auto& item) {
              return item.expression != nullptr && ExpressionRunsCheckpoint(*item.expression);
            })) {
          return true;
        }
        break;
      }
      default:
        break;
    }
  }
  return false;
}

inline bool CTEMapRunsCheckpoint(const duckdb::QueryNode& node) {
  for (const auto& entry : node.cte_map.map) {
    if (entry.second != nullptr && entry.second->query_node != nullptr &&
        QueryNodeRunsCheckpoint(*entry.second->query_node)) {
      return true;
    }
  }
  return false;
}

inline bool MergeActionsRunCheckpoint(const duckdb::MergeIntoAction& action) {
  return (action.condition != nullptr && ExpressionRunsCheckpoint(*action.condition)) ||
         UpdateSetInfoRunsCheckpoint(action.update_info.get()) ||
         ExpressionsRunCheckpoint(action.expressions);
}

inline bool QueryNodeRunsCheckpoint(const duckdb::QueryNode& node) {
  if (CTEMapRunsCheckpoint(node) || ModifiersRunCheckpoint(node)) {
    return true;
  }
  switch (node.type) {
    case duckdb::QueryNodeType::SELECT_NODE: {
      const auto& select = node.Cast<duckdb::SelectNode>();
      return (select.from_table != nullptr && TableRefRunsCheckpoint(*select.from_table)) ||
             ExpressionsRunCheckpoint(select.select_list) ||
             (select.where_clause != nullptr && ExpressionRunsCheckpoint(*select.where_clause)) ||
             (select.having != nullptr && ExpressionRunsCheckpoint(*select.having)) ||
             (select.qualify != nullptr && ExpressionRunsCheckpoint(*select.qualify)) ||
             ExpressionsRunCheckpoint(select.groups.group_expressions);
    }
    case duckdb::QueryNodeType::SET_OPERATION_NODE: {
      const auto& set_operation = node.Cast<duckdb::SetOperationNode>();
      return std::ranges::any_of(set_operation.children, [](const auto& child) {
        return child != nullptr && QueryNodeRunsCheckpoint(*child);
      });
    }
    case duckdb::QueryNodeType::CTE_NODE: {
      const auto& cte = node.Cast<duckdb::CTENode>();
      return (cte.query != nullptr && QueryNodeRunsCheckpoint(*cte.query)) ||
             (cte.child != nullptr && QueryNodeRunsCheckpoint(*cte.child));
    }
    case duckdb::QueryNodeType::RECURSIVE_CTE_NODE: {
      const auto& cte = node.Cast<duckdb::RecursiveCTENode>();
      return (cte.left != nullptr && QueryNodeRunsCheckpoint(*cte.left)) ||
             (cte.right != nullptr && QueryNodeRunsCheckpoint(*cte.right)) ||
             ExpressionsRunCheckpoint(cte.key_targets);
    }
    case duckdb::QueryNodeType::INSERT_QUERY_NODE: {
      const auto& insert = node.Cast<duckdb::InsertQueryNode>();
      const duckdb::OnConflictInfo* const conflict = insert.on_conflict_info.get();
      return (insert.select_statement != nullptr && insert.select_statement->node != nullptr &&
              QueryNodeRunsCheckpoint(*insert.select_statement->node)) ||
             ExpressionsRunCheckpoint(insert.returning_list) ||
             (insert.table_ref != nullptr && TableRefRunsCheckpoint(*insert.table_ref)) ||
             (conflict != nullptr &&
              ((conflict->condition != nullptr && ExpressionRunsCheckpoint(*conflict->condition)) ||
               UpdateSetInfoRunsCheckpoint(conflict->set_info.get())));
    }
    case duckdb::QueryNodeType::UPDATE_QUERY_NODE: {
      const auto& update = node.Cast<duckdb::UpdateQueryNode>();
      return (update.table != nullptr && TableRefRunsCheckpoint(*update.table)) ||
             (update.from_table != nullptr && TableRefRunsCheckpoint(*update.from_table)) ||
             ExpressionsRunCheckpoint(update.returning_list) ||
             UpdateSetInfoRunsCheckpoint(update.set_info.get());
    }
    case duckdb::QueryNodeType::DELETE_QUERY_NODE: {
      const auto& remove = node.Cast<duckdb::DeleteQueryNode>();
      return (remove.condition != nullptr && ExpressionRunsCheckpoint(*remove.condition)) ||
             (remove.table != nullptr && TableRefRunsCheckpoint(*remove.table)) ||
             std::ranges::any_of(remove.using_clauses,
                                 [](const auto& clause) {
                                   return clause != nullptr && TableRefRunsCheckpoint(*clause);
                                 }) ||
             ExpressionsRunCheckpoint(remove.returning_list);
    }
    case duckdb::QueryNodeType::MERGE_QUERY_NODE: {
      const auto& merge = node.Cast<duckdb::MergeQueryNode>();
      if ((merge.target != nullptr && TableRefRunsCheckpoint(*merge.target)) ||
          (merge.source != nullptr && TableRefRunsCheckpoint(*merge.source)) ||
          (merge.join_condition != nullptr && ExpressionRunsCheckpoint(*merge.join_condition)) ||
          ExpressionsRunCheckpoint(merge.returning_list)) {
        return true;
      }
      return std::ranges::any_of(merge.actions, [](const auto& actions) {
        return std::ranges::any_of(actions.second, [](const auto& action) {
          return action != nullptr && MergeActionsRunCheckpoint(*action);
        });
      });
    }
    case duckdb::QueryNodeType::COPY_QUERY_NODE: {
      const auto& copy = node.Cast<duckdb::CopyQueryNode>();
      return copy.info != nullptr && copy.info->select_statement != nullptr &&
             QueryNodeRunsCheckpoint(*copy.info->select_statement);
    }
    case duckdb::QueryNodeType::STATEMENT_NODE: {
      const auto& statement = node.Cast<duckdb::StatementNode>();
      return RunsCheckpointMaintenance(statement.stmt);
    }
    default:
      return false;
  }
}

inline bool RunsCheckpointMaintenance(const duckdb::SQLStatement& statement) {
  switch (statement.type) {
    case duckdb::StatementType::CALL_STATEMENT: {
      const auto& call = statement.Cast<duckdb::CallStatement>();
      return call.function != nullptr && FunctionExpressionIsCheckpoint(*call.function);
    }
    case duckdb::StatementType::PRAGMA_STATEMENT: {
      const auto& pragma = statement.Cast<duckdb::PragmaStatement>();
      return pragma.info != nullptr && IsCheckpointFunction(pragma.info->name.GetIdentifierName());
    }
    case duckdb::StatementType::SELECT_STATEMENT: {
      const auto& select = statement.Cast<duckdb::SelectStatement>();
      return select.node != nullptr && QueryNodeRunsCheckpoint(*select.node);
    }
    case duckdb::StatementType::INSERT_STATEMENT: {
      const auto& insert = statement.Cast<duckdb::InsertStatement>();
      return insert.node != nullptr && QueryNodeRunsCheckpoint(*insert.node);
    }
    case duckdb::StatementType::UPDATE_STATEMENT: {
      const auto& update = statement.Cast<duckdb::UpdateStatement>();
      return update.node != nullptr && QueryNodeRunsCheckpoint(*update.node);
    }
    case duckdb::StatementType::DELETE_STATEMENT: {
      const auto& remove = statement.Cast<duckdb::DeleteStatement>();
      return remove.node != nullptr && QueryNodeRunsCheckpoint(*remove.node);
    }
    case duckdb::StatementType::MERGE_INTO_STATEMENT: {
      const auto& merge = statement.Cast<duckdb::MergeIntoStatement>();
      return merge.node != nullptr && QueryNodeRunsCheckpoint(*merge.node);
    }
    case duckdb::StatementType::CREATE_STATEMENT: {
      const auto& create = statement.Cast<duckdb::CreateStatement>();
      if (create.info == nullptr) {
        return false;
      }
      if (create.info->type == duckdb::CatalogType::TABLE_ENTRY) {
        const auto& table = create.info->Cast<duckdb::CreateTableInfo>();
        return table.query != nullptr && table.query->node != nullptr &&
               QueryNodeRunsCheckpoint(*table.query->node);
      }
      if (create.info->type == duckdb::CatalogType::VIEW_ENTRY) {
        const auto& view = create.info->Cast<duckdb::CreateViewInfo>();
        return view.query != nullptr && view.query->node != nullptr &&
               QueryNodeRunsCheckpoint(*view.query->node);
      }
      return false;
    }
    case duckdb::StatementType::COPY_STATEMENT: {
      const auto& copy = statement.Cast<duckdb::CopyStatement>();
      return copy.info != nullptr && copy.info->select_statement != nullptr &&
             QueryNodeRunsCheckpoint(*copy.info->select_statement);
    }
    case duckdb::StatementType::EXPLAIN_STATEMENT: {
      const auto& explain = statement.Cast<duckdb::ExplainStatement>();
      return explain.stmt != nullptr && RunsCheckpointMaintenance(*explain.stmt);
    }
    case duckdb::StatementType::PREPARE_STATEMENT: {
      const auto& prepare = statement.Cast<duckdb::PrepareStatement>();
      return prepare.statement != nullptr && RunsCheckpointMaintenance(*prepare.statement);
    }
    default:
      return false;
  }
}

inline bool StatementCopiesToServerFile(const duckdb::SQLStatement& statement) {
  if (statement.type == duckdb::StatementType::COPY_STATEMENT) {
    const auto& copy = statement.Cast<duckdb::CopyStatement>();
    return copy.info != nullptr && !copy.info->is_from && !copy.info->file_path.empty();
  }
  if (statement.type == duckdb::StatementType::EXPLAIN_STATEMENT) {
    const auto& explain = statement.Cast<duckdb::ExplainStatement>();
    return explain.stmt != nullptr && StatementCopiesToServerFile(*explain.stmt);
  }
  return false;
}

inline const duckdb::PreparedStatementData* PreparedDataOf(
    const duckdb::PreparedStatement& handle) {
  if (handle.TryGetContext() == nullptr) {
    return nullptr;
  }
  const auto& prepared = duckdb::ClientData::Get(*handle.TryGetContext()).prepared_statements;
  const auto entry = prepared.find(duckdb::Identifier(handle.GetName()));
  if (entry == prepared.end() || !entry->second) {
    return nullptr;
  }
  return entry->second.get();
}

inline const duckdb::SQLStatement* UnboundStatement(const duckdb::PreparedStatement& handle) {
  const duckdb::PreparedStatementData* const data = PreparedDataOf(handle);
  return data != nullptr ? data->unbound_statement.get() : nullptr;
}

inline bool OperatorRunsCheckpoint(const duckdb::PhysicalOperator& op) {
  if (op.type == duckdb::PhysicalOperatorType::TABLE_SCAN) {
    const auto& scan = op.Cast<duckdb::PhysicalTableScan>();
    const auto& definition = scan.function.GetDefinition();
    if (definition != nullptr && IsCheckpointFunction(definition->GetName().GetIdentifierName())) {
      return true;
    }
  }
  if (op.type == duckdb::PhysicalOperatorType::PREPARE) {
    const auto& prepare = op.Cast<duckdb::PhysicalPrepare>();
    if (prepare.prepared != nullptr && prepare.prepared->physical_plan != nullptr &&
        OperatorRunsCheckpoint(prepare.prepared->physical_plan->Root())) {
      return true;
    }
  }
  std::vector<const duckdb::PhysicalOperator*> children;
  for (const auto& child : op.children) {
    children.push_back(&child.get());
  }
  return std::ranges::any_of(children,
                             [](const auto* child) { return OperatorRunsCheckpoint(*child); });
}

inline bool BoundStatementRunsCheckpoint(const duckdb::PreparedStatement& handle) {
  const duckdb::PreparedStatementData* const data = PreparedDataOf(handle);
  return data != nullptr && data->physical_plan != nullptr &&
         OperatorRunsCheckpoint(data->physical_plan->Root());
}

}
