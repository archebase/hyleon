#include "pgwire/session.hpp"
#include <duckdb.h>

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
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/client_data.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/main/database_manager.hpp>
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

#include "command_tag.hpp"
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
#include "pgwire/ascii_case.hpp"
#include "pgwire/binary.hpp"
#include "pgwire/buffer.hpp"
#include "pgwire/copy.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/identifier_char.hpp"
#include "pgwire/pg_compat.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/types.hpp"
#include "pgwire/values.hpp"
#include "pgwire/whitespace.hpp"
#include "session_internal.hpp"
#include "sql_escapes.hpp"
#include "sql_tokens.hpp"
#include "statement_text.hpp"

namespace hyleon::pgwire {

namespace internal {

void SendReply(Buffer& reply, MessageSink& sink) {
  if (reply.Size() == 0) {
    return;
  }
  Buffer delivered(std::move(reply.Data()));
  reply.Clear();
  try {
    sink.Send(delivered);
  } catch (const ConnectionLost&) {
    throw;
  } catch (const std::bad_alloc&) {
    throw;
  } catch (const std::exception& error) {
    throw ConnectionLost(DescribeFailure(error, "the client stopped accepting bytes").message);
  }
}

}

namespace {

std::string BinaryTypeLabel(uint32_t type_oid) {
  const std::string_view name = PgTypeName(type_oid);
  return name.empty() ? std::to_string(type_oid) : std::string(name);
}

std::string RecordedButUnenforcedNotice(std::string_view subject) {
  return std::string(subject) +
         " is recorded but not enforced: a Lance table keeps no unique constraint, so INSERT"
         " does not check it; for idempotent writes declare ON CONFLICT, which the server runs"
         " as MERGE, or SET hyleon_strict_unique = true to refuse an INSERT that does not";
}

std::vector<std::string> UniqueConstraintNotices(duckdb::PreparedStatement& handle) {
  std::vector<std::string> notices;
  if (!handle.MetadataAvailable()) {
    return notices;
  }
  const auto& prepared = duckdb::ClientData::Get(*handle.TryGetContext()).prepared_statements;
  const auto entry = prepared.find(duckdb::Identifier(handle.GetName()));
  if (entry == prepared.end() || !entry->second || !entry->second->unbound_statement) {
    return notices;
  }
  const duckdb::SQLStatement* const bound = entry->second->unbound_statement.get();
  if (bound->type != duckdb::StatementType::CREATE_STATEMENT) {
    return notices;
  }
  const auto& create = bound->Cast<duckdb::CreateStatement>();
  if (create.info == nullptr || create.info->type != duckdb::CatalogType::TABLE_ENTRY) {
    return notices;
  }
  auto& table = create.info->Cast<duckdb::CreateTableInfo>();
  bool primary = false;
  bool unique = false;
  for (auto& constraint : table.constraints) {
    if (constraint->type != duckdb::ConstraintType::UNIQUE) {
      continue;
    }
    if (constraint->Cast<duckdb::UniqueConstraint>().IsPrimaryKey()) {
      primary = true;
    } else {
      unique = true;
    }
  }
  if (primary) {
    notices.emplace_back(RecordedButUnenforcedNotice("the primary key of this table"));
  }
  if (unique) {
    notices.emplace_back(RecordedButUnenforcedNotice("a UNIQUE constraint on this table"));
  }
  return notices;
}

bool IsCheckpointFunction(std::string_view name) {
  return EqualFold(name, "checkpoint") || EqualFold(name, "force_checkpoint");
}

bool FunctionExpressionIsCheckpoint(const duckdb::ParsedExpression& expression) {
  if (expression.GetExpressionClass() != duckdb::ExpressionClass::FUNCTION) {
    return false;
  }
  const auto& function = expression.Cast<duckdb::FunctionExpression>();
  return IsCheckpointFunction(function.GetQualifiedName().Name().GetIdentifierName());
}

bool QueryNodeRunsCheckpoint(const duckdb::QueryNode& node);

bool RunsCheckpointMaintenance(const duckdb::SQLStatement& statement);

bool ExpressionRunsCheckpoint(const duckdb::ParsedExpression& expression) {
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

bool ExpressionsRunCheckpoint(
    const duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>>& expressions) {
  return std::ranges::any_of(expressions, [](const auto& expression) {
    return expression != nullptr && ExpressionRunsCheckpoint(*expression);
  });
}

bool UpdateSetInfoRunsCheckpoint(const duckdb::UpdateSetInfo* info) {
  return info != nullptr &&
         ((info->condition != nullptr && ExpressionRunsCheckpoint(*info->condition)) ||
          ExpressionsRunCheckpoint(info->expressions));
}

bool TableRefRunsCheckpoint(const duckdb::TableRef& ref) {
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

bool ModifiersRunCheckpoint(const duckdb::QueryNode& node) {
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

bool CTEMapRunsCheckpoint(const duckdb::QueryNode& node) {
  for (const auto& entry : node.cte_map.map) {
    if (entry.second != nullptr && entry.second->query_node != nullptr &&
        QueryNodeRunsCheckpoint(*entry.second->query_node)) {
      return true;
    }
  }
  return false;
}

bool MergeActionsRunCheckpoint(const duckdb::MergeIntoAction& action) {
  return (action.condition != nullptr && ExpressionRunsCheckpoint(*action.condition)) ||
         UpdateSetInfoRunsCheckpoint(action.update_info.get()) ||
         ExpressionsRunCheckpoint(action.expressions);
}

bool QueryNodeRunsCheckpoint(const duckdb::QueryNode& node) {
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

bool RunsCheckpointMaintenance(const duckdb::SQLStatement& statement) {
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

bool StatementCopiesToServerFile(const duckdb::SQLStatement& statement) {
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

const duckdb::PreparedStatementData* PreparedDataOf(const duckdb::PreparedStatement& handle) {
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

const duckdb::SQLStatement* UnboundStatement(const duckdb::PreparedStatement& handle) {
  const duckdb::PreparedStatementData* const data = PreparedDataOf(handle);
  return data != nullptr ? data->unbound_statement.get() : nullptr;
}

bool OperatorRunsCheckpoint(const duckdb::PhysicalOperator& op) {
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

bool BoundStatementRunsCheckpoint(const duckdb::PreparedStatement& handle) {
  const duckdb::PreparedStatementData* const data = PreparedDataOf(handle);
  return data != nullptr && data->physical_plan != nullptr &&
         OperatorRunsCheckpoint(data->physical_plan->Root());
}

bool ReadDdlObjectName(std::string_view sql, size_t& pos, duckdb::QualifiedName& name,
                       std::string& leaf) {
  std::vector<duckdb::Identifier> path;
  for (;;) {
    pos = SkipTrivia(sql, pos);
    std::string part;
    if (pos < sql.size() && sql[pos] == '"') {
      const ScannedQuote quoted = ScanQuoted(sql, pos, true, false);
      if (!quoted.terminated) {
        return false;
      }
      (void)DecodeSqlLiteral(sql.substr(pos, quoted.end - pos), SqlLiteralKind::kIdentifier, part);
      pos = quoted.end;
    } else {
      const size_t start = pos;
      while (pos < sql.size() && IsIdentifierChar(sql[pos])) {
        pos++;
      }
      part = std::string(sql.substr(start, pos - start));
    }
    if (part.empty()) {
      return false;
    }
    path.emplace_back(part);
    const size_t after_name = SkipTrivia(sql, pos);
    if (after_name >= sql.size() || sql[after_name] != '.') {
      pos = after_name;
      break;
    }
    pos = after_name + 1;
  }
  if (path.size() > 3) {
    return false;
  }
  leaf = path.back().GetIdentifierName();
  path.pop_back();
  name = duckdb::QualifiedName(std::move(path), duckdb::Identifier(leaf));
  return true;
}

bool SkipIfNotExists(std::string_view sql, size_t& pos) {
  for (;;) {
    const SqlLexeme lexeme = NextLexeme(sql, pos);
    if (lexeme.kind == SqlLexemeKind::kEnd) {
      return false;
    }
    if (lexeme.kind != SqlLexemeKind::kWord || !EqualFold(lexeme.text, "IF")) {
      continue;
    }
    size_t probe = pos;
    const SqlLexeme not_lexeme = NextLexeme(sql, probe);
    if (not_lexeme.kind != SqlLexemeKind::kWord || !EqualFold(not_lexeme.text, "NOT")) {
      continue;
    }
    const SqlLexeme exists = NextLexeme(sql, probe);
    if (exists.kind != SqlLexemeKind::kWord || !EqualFold(exists.text, "EXISTS")) {
      continue;
    }
    pos = probe;
    return true;
  }
}

std::string CreatedObjectLeafName(std::string_view sql) {
  size_t pos = 0;
  if (!SkipIfNotExists(sql, pos)) {
    return {};
  }
  duckdb::QualifiedName name;
  std::string leaf;
  if (!ReadDdlObjectName(sql, pos, name, leaf)) {
    return {};
  }
  return leaf;
}

std::vector<std::string_view> SplitStatements(std::string_view sql) {
  std::vector<std::string_view> statements;
  for (const std::string_view piece : SplitTopLevel(sql, ';')) {
    const std::string_view trimmed = TrimSpace(piece);
    if (!trimmed.empty()) {
      statements.push_back(trimmed);
    }
  }
  return statements;
}

std::string_view StatementWord(std::string_view sql, size_t index) {
  size_t pos = 0;
  for (; index > 0; index--) {
    NextWord(sql, pos);
  }
  return NextWord(sql, pos);
}

bool ReturnsNoRows(duckdb::StatementType type, const StatementText& text) {
  return text.ReturnsNoRows(type);
}

bool IsBareTransactionControl(std::string_view sql) {
  size_t pos = 0;
  const std::string_view keyword = NextWord(sql, pos);
  const size_t after_keyword = pos;
  const std::string_view scope = NextWord(sql, pos);
  const bool scoped = EqualFold(scope, "WORK") || EqualFold(scope, "TRANSACTION");
  if (!scoped) {
    pos = after_keyword;
  }
  if (EqualFold(keyword, "START") && !(scoped && EqualFold(scope, "TRANSACTION"))) {
    return false;
  }
  size_t probe = pos;
  if (NextLexeme(sql, probe).kind == SqlLexemeKind::kEnd) {
    return true;
  }
  const bool begin = EqualFold(keyword, "BEGIN") || EqualFold(keyword, "START");
  if (begin) {
    return false;
  }
  size_t chain_pos = pos;
  if (!EqualFold(NextLexeme(sql, chain_pos).text, "AND")) {
    return false;
  }
  std::string_view suffix = NextWord(sql, chain_pos);
  if (EqualFold(suffix, "NO")) {
    suffix = NextWord(sql, chain_pos);
  }
  return EqualFold(suffix, "CHAIN") && NextLexeme(sql, chain_pos).kind == SqlLexemeKind::kEnd;
}

bool IsWriteStatement(duckdb::StatementType type) {
  switch (type) {
    case duckdb::StatementType::INSERT_STATEMENT:
    case duckdb::StatementType::UPDATE_STATEMENT:
    case duckdb::StatementType::DELETE_STATEMENT:
    case duckdb::StatementType::MERGE_INTO_STATEMENT:
    case duckdb::StatementType::CREATE_STATEMENT:
    case duckdb::StatementType::CREATE_FUNC_STATEMENT:
    case duckdb::StatementType::ALTER_STATEMENT:
    case duckdb::StatementType::DROP_STATEMENT:
    case duckdb::StatementType::COPY_DATABASE_STATEMENT:
    case duckdb::StatementType::EXPORT_STATEMENT:
    case duckdb::StatementType::ATTACH_STATEMENT:
    case duckdb::StatementType::DETACH_STATEMENT:
    case duckdb::StatementType::VACUUM_STATEMENT:
    case duckdb::StatementType::EXTENSION_STATEMENT:
    case duckdb::StatementType::UPDATE_EXTENSIONS_STATEMENT:
      return true;
    default:
      return false;
  }
}

std::string ExtensionStatementVerb(std::string_view sql) {
  const std::string_view word = StatementText(sql).First();
  if (word.empty()) {
    return duckdb::StatementTypeToString(duckdb::StatementType::EXTENSION_STATEMENT);
  }
  return UnfoldAscii(word);
}

std::string WriteStatementVerb(duckdb::StatementType type, std::string_view sql) {
  switch (type) {
    case duckdb::StatementType::INSERT_STATEMENT:
      return "INSERT";
    case duckdb::StatementType::UPDATE_STATEMENT:
      return "UPDATE";
    case duckdb::StatementType::DELETE_STATEMENT:
      return "DELETE";
    case duckdb::StatementType::MERGE_INTO_STATEMENT:
      return "MERGE";
    case duckdb::StatementType::CREATE_STATEMENT:
      return "CREATE";
    case duckdb::StatementType::CREATE_FUNC_STATEMENT:
      return "CREATE FUNCTION";
    case duckdb::StatementType::ALTER_STATEMENT:
      return "ALTER";
    case duckdb::StatementType::DROP_STATEMENT:
      return "DROP";
    case duckdb::StatementType::COPY_STATEMENT:
      return "COPY";
    case duckdb::StatementType::COPY_DATABASE_STATEMENT:
      return "COPY DATABASE";
    case duckdb::StatementType::EXPORT_STATEMENT:
      return "EXPORT";
    case duckdb::StatementType::ATTACH_STATEMENT:
      return "ATTACH";
    case duckdb::StatementType::DETACH_STATEMENT:
      return "DETACH";
    case duckdb::StatementType::VACUUM_STATEMENT:
      return "VACUUM";
    case duckdb::StatementType::EXTENSION_STATEMENT:
      return ExtensionStatementVerb(sql);
    case duckdb::StatementType::UPDATE_EXTENSIONS_STATEMENT:
      return "UPDATE EXTENSIONS";
    case duckdb::StatementType::EXPLAIN_STATEMENT:
      return "EXPLAIN";
    default:
      return duckdb::StatementTypeToString(type);
  }
}

std::optional<FailureReport> ApplyStartupTimezone(
    duckdb::Connection& connection, const std::string& timezone,
    std::map<std::string, std::string, std::less<>>& settings) {
  auto applied = connection.Query(SetTimeZoneSql(timezone));
  if (Failed(applied.get())) {
    return DescribeFailure(applied.get());
  }
  auto current = connection.Query("SELECT current_setting('TimeZone')");
  if (Failed(current.get())) {
    return DescribeFailure(current.get());
  }
  if (current->RowCount() == 0) {
    return DescribeFailure("the session TimeZone could not be read back");
  }
  settings["TimeZone"] = FirstValue(*current).ToString();
  return std::nullopt;
}

std::string StartupSettingValue(const SettingDefinition& definition, const SessionOptions& options,
                                const std::string& application_name) {
  switch (definition.default_kind) {
    case SettingDefault::kApplicationName:
      return application_name;
    case SettingDefault::kTimeZone:
      return options.timezone;
    case SettingDefault::kServerVersion:
      return options.server_version;
    case SettingDefault::kSessionUser:
      return options.user;
    case SettingDefault::kScramIterations:
      return std::to_string(ScramIterations());
    case SettingDefault::kServerVersionNum:
      return std::to_string(ParseServerVersionNum(options.server_version));
    case SettingDefault::kLiteral:
      break;
  }
  return std::string(definition.literal_default);
}

void PopulateStartupSettings(std::map<std::string, std::string, std::less<>>& settings,
                             const SessionOptions& options, const std::string& application_name) {
  for (const auto& definition : SessionSettings()) {
    settings[std::string(definition.name)] =
        StartupSettingValue(definition, options, application_name);
  }
}

std::optional<FailureReport> ReportedServerVersion(duckdb::Connection& connection,
                                                   const SessionOptions& options,
                                                   std::string& reported) {
  auto engine_version = connection.Query("SELECT version()");
  if (Failed(engine_version.get())) {
    return DescribeFailure(engine_version.get());
  }
  if (engine_version->RowCount() == 0) {
    return DescribeFailure("the engine version could not be read");
  }
  const std::string base =
      options.server_version.empty() ? std::string("16.0") : options.server_version;
  reported = "PostgreSQL " + base + " (Hyleon " + FirstValue(*engine_version).ToString() + ")";
  return std::nullopt;
}

std::string GrammarExtensionsSql(const std::vector<std::string>& extensions) {
  std::string sql = "SET active_grammar_extensions=[";
  for (size_t index = 0; index < extensions.size(); index++) {
    if (index > 0) {
      sql += ", ";
    }
    sql += duckdb::SQLString::ToString(extensions[index]);
  }
  sql += "]";
  return sql;
}

std::string JoinSettingList(std::string_view value) {
  std::vector<std::string> elements;
  if (!SplitSettingList(value, elements)) {
    return std::string(value);
  }
  return EncodeSettingList(elements);
}

std::optional<FailureReport> TableColumns(duckdb::Connection& connection, const std::string& target,
                                          std::vector<std::string>& columns) {
  auto prepared = connection.Prepare("SELECT * FROM " + target);
  if (Failed(prepared.get())) {
    return DescribeFailure(prepared.get());
  }
  for (const auto& name : prepared->GetNames()) {
    columns.push_back(name.GetIdentifierName());
  }
  return std::nullopt;
}

std::optional<FailureReport> AvailableDatabases(duckdb::Connection& connection,
                                                std::string& summary) {
  auto result = connection.Query(
      "SELECT string_agg(database_name, ', ' ORDER BY database_name) FROM duckdb_databases()");
  if (Failed(result.get())) {
    return DescribeFailure(result.get());
  }
  auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) {
    summary = "no database of that name is served";
    return std::nullopt;
  }
  const auto names = chunk->GetValue(0, 0).ToString();
  summary = names.empty() ? "no database of that name is served" : "available databases: " + names;
  return std::nullopt;
}

}

std::string CheckpointRefusalMessage() {
  return "CHECKPOINT cannot run on this server: the catalog keeps Lance tables that DuckDB "
         "cannot checkpoint, and a failed checkpoint invalidates the database";
}

bool PreparedStatementRunsCheckpoint(const duckdb::PreparedStatement& handle) {
  const duckdb::SQLStatement* const unbound = UnboundStatement(handle);
  return (unbound != nullptr && RunsCheckpointMaintenance(*unbound)) ||
         BoundStatementRunsCheckpoint(handle);
}

bool Session::SkipRedundantTransactionControl(const StatementText& text) {
  const auto control = text.TransactionControl();
  if (!control.has_value() || !IsBareTransactionControl(text.Text())) {
    return false;
  }
  if (state_ != TransactionState::Idle && control == CommandTagKind::kBegin) {
    AppendNoticeResponse(out_, {SEVERITY_WARNING, sqlstate::ACTIVE_SQL_TRANSACTION,
                                "there is already a transaction in progress"});
    AppendCommandComplete(out_, CommandTagOf(CommandTagKind::kBegin, 0));
    return true;
  }
  if (state_ == TransactionState::Idle &&
      (control == CommandTagKind::kCommit || control == CommandTagKind::kRollback)) {
    AppendNoticeResponse(out_, {SEVERITY_WARNING, sqlstate::NO_ACTIVE_SQL_TRANSACTION,
                                "there is no transaction in progress"});
    AppendCommandComplete(out_, CommandTagOf(*control, 0));
    return true;
  }
  return false;
}

Session::Session(duckdb::shared_ptr<duckdb::DuckDB> database, SessionOptions options)
    : database_(std::move(database)), connection_(*database_), options_(std::move(options)) {}

Session::~Session() = default;

bool Session::Start(const std::string& application_name, MessageSink& sink) {
  PopulateStartupSettings(settings_, options_, application_name);

  if (!options_.timezone.empty()) {
    const std::optional<FailureReport> failure =
        ApplyStartupTimezone(connection_, options_.timezone, settings_);
    if (failure.has_value()) {
      ReportFatal(*failure, sink);
      return false;
    }
  }

  if (!options_.max_streaming_buffer_size.empty()) {
    const std::string sql = "SET max_streaming_buffer_size = " +
                            duckdb::SQLString::ToString(options_.max_streaming_buffer_size);
    if (!RunStartupSql(sql, sink)) {
      return false;
    }
  }

  if (!ApplyStartupMacros(sink)) {
    return false;
  }
  if (!SelectStartupCatalog(sink)) {
    return false;
  }
  if (!ApplyStartupOptions(sink)) {
    return false;
  }

  defaults_ = settings_;
  return true;
}

bool Session::ApplyStartupMacros(MessageSink& sink) {
  if (!options_.user.empty()) {
    const std::string identity = duckdb::SQLString::ToString(options_.user);
    for (const char* const name : {"current_user", "current_role", "session_user"}) {
      const std::string sql =
          std::string("CREATE OR REPLACE TEMPORARY MACRO ") + name + "() AS " + identity;
      if (!RunStartupSql(sql, sink)) {
        return false;
      }
    }
  }

  {
    std::string reported_version;
    const std::optional<FailureReport> failure =
        ReportedServerVersion(connection_, options_, reported_version);
    if (failure.has_value()) {
      ReportFatal(*failure, sink);
      return false;
    }
    auto result = connection_.Query("CREATE OR REPLACE TEMPORARY MACRO version() AS " +
                                    duckdb::SQLString::ToString(reported_version));
    if (Failed(result.get())) {
      ReportFatal(DescribeFailure(result.get(), "statement failed"), sink);
      return false;
    }
  }

  if (!options_.grammar_extensions.empty()) {
    auto result = connection_.Query(GrammarExtensionsSql(options_.grammar_extensions));
    if (Failed(result.get())) {
      ReportFatal(DescribeFailure(result.get(), "statement failed"), sink);
      return false;
    }
  }
  return true;
}

bool Session::SelectStartupCatalog(MessageSink& sink) {
  const bool maintenance = EqualFold(options_.requested_catalog, "postgres");
  const std::string catalog = options_.requested_catalog.empty() || maintenance
                                  ? options_.catalog
                                  : options_.requested_catalog;
  if (catalog.empty()) {
    return true;
  }
  const std::string sql = "USE " + duckdb::SQLQuotedIdentifier::ToString(catalog);
  auto result = connection_.Query(sql);
  if (Failed(result.get())) {
    if (result == nullptr) {
      ReportFatal(DescribeFailure("could not switch to database \"" + catalog + "\""), sink);
      return false;
    }
    const std::string message = result->GetErrorObject().Message();
    if (result->GetErrorType() != duckdb::ExceptionType::CATALOG) {
      ReportFatal(message, result->GetErrorType(), sink);
      return false;
    }
    if (!maintenance) {
      std::string databases;
      const std::optional<FailureReport> failure = AvailableDatabases(connection_, databases);
      if (failure.has_value()) {
        ReportFatal(*failure, sink);
        return false;
      }
      ReportFatal(sqlstate::INVALID_CATALOG_NAME,
                  "database \"" + catalog + "\" does not exist; " + databases, sink);
      return false;
    }
  }
  return true;
}

bool Session::ApplyStartupOptions(MessageSink& sink) {
  for (const auto& option : options_.startup_options) {
    const std::string_view canonical = CanonicalSetting(option.first);
    if (!canonical.empty()) {
      if (IsReadOnlySetting(canonical) || IsDeploymentOwnedSetting(canonical)) {
        ReportFatal(sqlstate::CANNOT_CHANGE_RUNTIME_PARAM,
                    "parameter \"" + option.first + "\" cannot be changed", sink);
        return false;
      }
      if (!ApplySessionSetting(canonical, option.second, sink)) {
        return false;
      }
      continue;
    }
    std::string value = option.second;
    if (IsListValuedSetting(option.first)) {
      value = JoinSettingList(value);
    }
    if (!RunStartupSql("SET " + duckdb::SQLQuotedIdentifier::ToString(option.first) + "=" +
                           duckdb::SQLString::ToString(value),
                       sink)) {
      return false;
    }
  }
  return true;
}

void Session::AppendStartupParameters(Buffer& out) const {
  for (const auto& definition : ReportedSettings()) {
    const auto entry = settings_.find(definition.name);
    AppendParameterStatus(
        out, {definition.name, entry == settings_.end() ? std::string_view() : entry->second});
  }
}

void Session::Interrupt() {
  connection_.Interrupt();
}

char Session::StatusByte() const {
  switch (state_) {
    case TransactionState::InTransaction:
      return TX_IN_TRANSACTION;
    case TransactionState::Failed:
      return TX_FAILED;
    case TransactionState::Idle:
    default:
      return TX_IDLE;
  }
}

void Session::Flush(MessageSink& sink) {
  ReleaseFreedMemory();
  FlushPending(sink);
}

void Session::FlushPending(MessageSink& sink) {
  internal::SendReply(out_, sink);
}

void Session::Sync(MessageSink& sink) {
  extended_failed_ = false;
  if (state_ == TransactionState::Idle) {
    portals_.clear();
  }
  AppendReadyForQuery(out_, StatusByte());
  Flush(sink);
}

void Session::SimpleQuery(std::string_view sql, MessageSink& sink) {
  extended_failed_ = false;
  portals_.erase(std::string());
  statements_.erase(std::string());
  const std::vector<std::string_view> statements = SplitStatements(sql);
  if (statements.empty()) {
    AppendEmptyQueryResponse(out_);
  } else {
    for (size_t i = 0; i < statements.size(); i++) {
      if (!ExecuteStatementSql(statements[i], sink)) {
        break;
      }
      if (copy_in_ != nullptr) {
        for (size_t rest = i + 1; rest < statements.size(); rest++) {
          pending_statements_.emplace_back(statements[rest]);
        }
        return;
      }
    }
  }
  AppendReadyForQuery(out_, StatusByte());
  Flush(sink);
}

bool SkipDdlModifiers(std::string_view sql, size_t& pos, bool create, std::string_view& object) {
  for (;;) {
    object = NextWord(sql, pos);
    if (object.empty()) {
      return false;
    }
    if (!create || !IsDdlModifier(object)) {
      break;
    }
  }
  if (!EqualFold(NextWord(sql, pos), "IF")) {
    return false;
  }
  if (create && !EqualFold(NextWord(sql, pos), "NOT")) {
    return false;
  }
  if (!EqualFold(NextWord(sql, pos), "EXISTS")) {
    return false;
  }
  return EqualFold(object, "TABLE");
}

enum class SkippedDdlKind : unsigned char { kFromQuery, kColumns, kDrop };

std::optional<SkippedDdlKind> SkippedDdlKindOf(const StatementText& text) {
  const std::string_view sql = text.Text();
  size_t pos = 0;
  const std::string_view verb = NextWord(sql, pos);
  const bool create = EqualFold(verb, "CREATE");
  if (!create && !EqualFold(verb, "DROP")) {
    return std::nullopt;
  }
  std::string_view object;
  if (!SkipDdlModifiers(sql, pos, create, object)) {
    return std::nullopt;
  }
  if (create) {
    return text.CreateFillsFromQuery() ? SkippedDdlKind::kFromQuery : SkippedDdlKind::kColumns;
  }
  return SkippedDdlKind::kDrop;
}

std::string SkippedDdlTag(SkippedDdlKind kind, const StatementText& text) {
  if (kind == SkippedDdlKind::kFromQuery) {
    return SelectTag(0);
  }
  return "CREATE " + UnfoldAscii(text.CreateObject());
}

bool Session::TrySkippedDdl(const StatementText& text) {
  if (ReadOnlyTransaction()) {
    return false;
  }
  const std::string_view sql = text.Text();
  const auto kind = SkippedDdlKindOf(text);
  if (!kind.has_value()) {
    return false;
  }
  const bool create = *kind != SkippedDdlKind::kDrop;
  size_t pos = 0;
  std::string_view object;
  NextWord(sql, pos);
  (void)SkipDdlModifiers(sql, pos, create, object);
  if (state_ != TransactionState::Idle) {
    return false;
  }
  duckdb::QualifiedName name;
  std::string leaf;
  if (!ReadDdlObjectName(sql, pos, name, leaf)) {
    return false;
  }
  const size_t after_name = SkipTrivia(sql, pos);
  if (after_name < sql.size() && sql[after_name] == ',') {
    return false;
  }
  if (create) {
    if (after_name < sql.size() && sql[after_name] != '(') {
      return false;
    }
  } else {
    const std::string_view trailer = NextWord(sql, pos);
    if (!trailer.empty() && !EqualFold(trailer, "CASCADE") && !EqualFold(trailer, "RESTRICT")) {
      return false;
    }
  }
  duckdb::optional_ptr<duckdb::CatalogEntry> existing;
  try {
    existing = duckdb::Catalog::GetEntry(
        *connection_.context,
        duckdb::EntryLookupInfo(duckdb::CatalogType::TABLE_ENTRY, std::move(name)),
        duckdb::OnEntryNotFound::RETURN_NULL);
  } catch (...) {
    return false;
  }
  if (create) {
    if (!existing) {
      return false;
    }
    AppendNoticeResponse(out_, {SEVERITY_NOTICE, sqlstate::DUPLICATE_TABLE,
                                "relation \"" + leaf + "\" already exists, skipping"});
  } else {
    if (existing) {
      return false;
    }
    AppendNoticeResponse(out_, {SEVERITY_NOTICE, sqlstate::UNDEFINED_TABLE,
                                "table \"" + leaf + "\" does not exist, skipping"});
  }
  AppendCommandComplete(out_, SkippedDdlTag(*kind, text));
  NoteStatement(
      create ? duckdb::StatementType::CREATE_STATEMENT : duckdb::StatementType::DROP_STATEMENT,
      text, true);
  return true;
}

bool Session::ExecuteStatementSql(std::string_view sql, MessageSink& sink) {
  std::optional<StatementText> text;
  const auto read_text = [&text, &sql]() -> const StatementText& {
    if (!text.has_value()) {
      text.emplace(sql);
    }
    return *text;
  };
  if (SkipRedundantTransactionControl(read_text())) {
    return true;
  }
  if (state_ == TransactionState::Failed && read_text().IsTransactionEnd()) {
    sql = "ROLLBACK";
    text.reset();
  }
  if (!RejectIfFailedTransaction(read_text(), sink)) {
    return false;
  }
  const SessionStatementOutcome session_option = TrySessionOption(sql, sink);
  if (session_option == SessionStatementOutcome::kHandled) {
    return true;
  }
  if (session_option == SessionStatementOutcome::kFailed) {
    return false;
  }
  const ExtensionStatementAttempt extension = TryExtensionStatement(sql, read_text(), sink);
  if (extension == ExtensionStatementAttempt::kHandled) {
    return true;
  }
  if (extension == ExtensionStatementAttempt::kFailed) {
    return false;
  }
  CopySyntax copy_syntax;
  CopyError copy_error;
  const CopyParseOutcome copy_outcome = ParseCopyStatement(sql, copy_syntax, copy_error);
  if (copy_outcome == CopyParseOutcome::Rejected) {
    ReportError(copy_error.sqlstate, copy_error.message, sink);
    return false;
  }
  if (copy_outcome == CopyParseOutcome::Accepted) {
    const CopyOutcome copy = TryStartCopy(copy_syntax.statement, sql, false, sink);
    if (copy == CopyOutcome::kHandled) {
      return true;
    }
    if (copy == CopyOutcome::kFailed) {
      return false;
    }
  }
  if (TrySkippedDdl(read_text())) {
    return true;
  }
  Statement statement;
  statement.copy_syntax = std::move(copy_syntax);
  if (!PrepareStatement(read_text(), statement, sink)) {
    return false;
  }
  duckdb::vector<duckdb::Value> no_values;
  return RunStatement(statement, no_values, {}, sink);
}

bool Session::RejectIfFailedTransaction(const StatementText& text, MessageSink& sink) {
  if (state_ != TransactionState::Failed || text.IsTransactionEnd() ||
      text.IsRollbackToSavepoint()) {
    return true;
  }
  ReportError(sqlstate::IN_FAILED_SQL_TRANSACTION, ABORTED_TRANSACTION_MESSAGE, sink);
  return false;
}

bool Session::ReadOnlyTransaction() const {
  if (state_ != TransactionState::Idle) {
    return transaction_read_only_ ||
           (connection_.context != nullptr && connection_.context->HasActiveTransaction() &&
            connection_.context->ActiveTransaction().IsReadOnly());
  }
  return EqualFold(SessionSetting("default_transaction_read_only"), "on");
}

bool Session::RefuseWriteInReadOnlyTransaction(duckdb::StatementType type, bool writes,
                                               std::string_view sql, MessageSink& sink) {
  if (!ReadOnlyTransaction() || (!writes && !IsWriteStatement(type))) {
    return false;
  }
  ReportError(sqlstate::READ_ONLY_SQL_TRANSACTION,
              "cannot execute " + WriteStatementVerb(type, sql) + " in a read-only transaction",
              sink);
  return true;
}

bool Session::RejectRewrite(const SqlRewriteFailure& failure, MessageSink& sink) {
  ReportError(failure.sqlstate, failure.message, sink);
  return false;
}

bool Session::RejectRewriteFailure(const std::optional<FailureReport>& table_columns_failure,
                                   const std::string& scope_error, MessageSink& sink) {
  if (table_columns_failure.has_value()) {
    ReportError(table_columns_failure->sqlstate, table_columns_failure->message, sink);
    return false;
  }
  if (!scope_error.empty()) {
    ReportError(sqlstate::FEATURE_NOT_SUPPORTED, scope_error, sink);
    return false;
  }
  return true;
}

bool Session::PrepareExtensionStatement(std::string_view sql, Statement& statement) const {
  if (!options_.extension_statement_handler) {
    return false;
  }
  const ExtensionStatementInfo info = options_.extension_statement_handler->Inspect(sql);
  if (!info.handled) {
    return false;
  }
  statement.sql = std::string(sql);
  statement.text = StatementText(statement.sql);
  statement.extension_statement = true;
  statement.extension_command_tag = info.command_tag;
  statement.returns_rows = info.returns_rows;
  statement.fields = info.fields;
  statement.writes = true;
  return true;
}

std::string Session::CurrentCatalog() const {
  if (!connection_.context) {
    return {};
  }
  try {
    return duckdb::DatabaseManager::TryGetDefaultDatabase(*connection_.context).GetIdentifierName();
  } catch (...) {
    return {};
  }
}

Session::ExtensionStatementAttempt Session::TryExtensionStatement(std::string_view sql,
                                                                  const StatementText& text,
                                                                  MessageSink& sink) {
  if (!options_.extension_statement_handler) {
    return ExtensionStatementAttempt::kNotHandled;
  }
  const ExtensionStatementInfo info = options_.extension_statement_handler->Inspect(sql);
  if (!info.handled) {
    return ExtensionStatementAttempt::kNotHandled;
  }
  if (state_ != TransactionState::Idle) {
    NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, text, false);
    ReportError(sqlstate::FEATURE_NOT_SUPPORTED, "extension statements must run under autocommit",
                sink);
    return ExtensionStatementAttempt::kFailed;
  }
  if (ReadOnlyTransaction()) {
    NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, text, false);
    ReportError(sqlstate::READ_ONLY_SQL_TRANSACTION,
                "cannot execute extension statements in a read-only transaction", sink);
    return ExtensionStatementAttempt::kFailed;
  }
  ExtensionStatementOutcome outcome;
  try {
    outcome = options_.extension_statement_handler->Execute(sql, CurrentCatalog());
  } catch (const std::exception& error) {
    NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, text, false);
    ReportError(DescribeFailure(error, "extension statement failed"), sink);
    return ExtensionStatementAttempt::kFailed;
  }
  if (!outcome.ok) {
    NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, text, false);
    ReportError(outcome.sqlstate.empty() ? sqlstate::INTERNAL_ERROR : outcome.sqlstate,
                outcome.message, sink);
    return ExtensionStatementAttempt::kFailed;
  }
  if (outcome.returns_rows) {
    AppendRowDescription(out_, outcome.fields);
    for (const std::vector<std::string>& row : outcome.rows) {
      std::vector<std::string_view> fields;
      fields.reserve(row.size());
      for (const std::string& field : row) {
        fields.emplace_back(field);
      }
      std::string error;
      if (!AppendRowTextFields(out_, fields, error)) {
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED, error, sink);
        return ExtensionStatementAttempt::kFailed;
      }
      if (ReplyBufferFull(out_.Size())) {
        FlushPending(sink);
      }
    }
  }
  AppendCommandComplete(out_, outcome.command_tag.empty() ? info.command_tag : outcome.command_tag);
  NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, text, true);
  return ExtensionStatementAttempt::kHandled;
}

bool Session::PrepareStatement(const StatementText& text, Statement& statement, MessageSink& sink) {
  std::vector<TempTableAtCommit> tables_at_commit;
  std::vector<DomainChange> domain_changes;
  std::string rewrite_error;
  std::optional<FailureReport> table_columns_failure;
  SqlRewriteError rewrite_failure;
  RewriteScope scope{options_.catalog, &settings_, &tables_at_commit};
  scope.error = &rewrite_error;
  scope.table_columns = [this, &table_columns_failure](const std::string& target) {
    std::vector<std::string> columns;
    table_columns_failure = TableColumns(connection_, target, columns);
    return columns;
  };
  scope.domains = &domains_;
  scope.domain_changes = &domain_changes;
  const std::string rewritten(
      RewritePostgresSql(text.Text(), statement.copy_syntax, scope, &rewrite_failure));
  if (rewrite_failure.has_value()) {
    return RejectRewrite(*rewrite_failure, sink);
  }
  if (!RejectRewriteFailure(table_columns_failure, rewrite_error, sink)) {
    return false;
  }
  statement.handle = connection_.Prepare(rewritten);
  if (Failed(statement.handle.get())) {
    FailureReport failure = DescribeFailure(statement.handle.get(), "could not prepare statement");
    if (failure.message.find("conflict target are not referenced") != std::string::npos ||
        failure.message.find("specify ON CONFLICT columns manually") != std::string::npos) {
      failure.message =
          "ON CONFLICT needs the conflict columns on a Lance table: write ON CONFLICT (id) DO "
          "UPDATE ... or ON CONFLICT (id) DO NOTHING, which the server runs as MERGE INTO";
    }
    statement.handle = nullptr;
    ReportError(failure, sink);
    return false;
  }
  if (PreparedStatementRunsCheckpoint(*statement.handle)) {
    statement.handle = nullptr;
    ReportError(sqlstate::FEATURE_NOT_SUPPORTED, CheckpointRefusalMessage(), sink);
    return false;
  }
  statement.sql = rewritten;
  statement.text = text;
  statement.tables_at_commit = std::move(tables_at_commit);
  statement.domain_changes = std::move(domain_changes);

  for (const auto& notice : UniqueConstraintNotices(*statement.handle)) {
    AppendNoticeResponse(out_, {SEVERITY_NOTICE, sqlstate::WARNING, notice});
  }

  const duckdb::idx_t param_count = statement.handle->GetParameterCount();
  if (!FitsWireCount(param_count)) {
    statement.handle = nullptr;
    ReportError(sqlstate::PROGRAM_LIMIT_EXCEEDED,
                WireCountExceeded("statement parameters", param_count), sink);
    return false;
  }
  statement.param_oids.assign(param_count, pg_oid::TEXT);
  const auto expected = statement.handle->GetExpectedParameterTypes();
  for (const auto& entry : statement.handle->GetNamedParameterMap()) {
    if (entry.second == 0 || entry.second > param_count) {
      continue;
    }
    const auto type = expected.find(entry.first.GetIdentifierName());
    if (type != expected.end()) {
      statement.param_oids[entry.second - 1] = MapLogicalType(type->second).oid;
    }
  }

  const duckdb::StatementType statement_type = statement.handle->GetStatementType();
  statement.metadata_deferred = !statement.handle->MetadataAvailable();
  const duckdb::SQLStatement* const unbound = UnboundStatement(*statement.handle);
  statement.writes =
      !statement.handle->GetStatementProperties().IsReadOnly() ||
      (statement.metadata_deferred && statement_type == duckdb::StatementType::PRAGMA_STATEMENT) ||
      (unbound != nullptr && StatementCopiesToServerFile(*unbound));
  const duckdb::idx_t column_count = statement.handle->ColumnCount();
  if (!FitsWireCount(column_count)) {
    statement.handle = nullptr;
    ReportError(sqlstate::PROGRAM_LIMIT_EXCEEDED,
                WireCountExceeded("statement result columns", column_count), sink);
    return false;
  }
  const bool reports_rows = column_count > 0 && !ReturnsNoRows(statement_type, text) &&
                            !text.DataModifyingWithCte() && !text.CreateFillsFromQuery();
  statement.returns_rows = reports_rows;
  if (!reports_rows) {
    return true;
  }

  statement.fields.reserve(column_count);
  statement.field_types.reserve(column_count);
  for (duckdb::idx_t i = 0; i < column_count; i++) {
    const duckdb::LogicalType& column_type = statement.handle->GetTypes()[i];
    statement.fields.push_back(
        MakeFieldDescription(statement.handle->GetNames()[i].GetIdentifierName(), column_type));
    statement.field_types.push_back(column_type);
  }
  return true;
}

bool Session::DecodeBindParameters(const Statement& statement,
                                   const std::vector<ParamValue>& params,
                                   duckdb::vector<duckdb::Value>& values, MessageSink& sink) {
  values.reserve(params.size());
  for (size_t i = 0; i < params.size(); i++) {
    const ParamValue& param = params[i];
    if (param.format == FORMAT_TEXT) {
      values.push_back(param.is_null ? duckdb::Value() : duckdb::Value(param.data));
      continue;
    }
    if (param.format != FORMAT_BINARY) {
      ReportError(sqlstate::INVALID_PARAMETER_VALUE, UnsupportedFormatCode(param.format), sink);
      return false;
    }
    const uint32_t type_oid =
        i < statement.param_oids.size() ? statement.param_oids[i] : pg_oid::TEXT;
    if (!SupportsBinaryType(type_oid)) {
      ReportError(sqlstate::UNDEFINED_FUNCTION,
                  "no binary input function available for type " + BinaryTypeLabel(type_oid), sink);
      return false;
    }
    if (param.is_null) {
      values.push_back(duckdb::Value());
      continue;
    }
    CopyValue decoded;
    const BinaryValueStatus status = DecodeBinaryValue(type_oid, param.data, decoded);
    if (status == BinaryValueStatus::Ok) {
      values.push_back(CopyValueToValue(decoded));
      continue;
    }
    if (status == BinaryValueStatus::OutOfRange) {
      ReportError(sqlstate::DATETIME_FIELD_OVERFLOW,
                  "the time value of bind parameter " + std::to_string(i + 1) +
                      " is outside the range this server can represent",
                  sink);
      return false;
    }
    const bool truncated = status == BinaryValueStatus::Truncated;
    ReportError(truncated ? std::string(sqlstate::PROTOCOL_VIOLATION)
                          : std::string(sqlstate::INVALID_BINARY_REPRESENTATION),
                truncated
                    ? std::string("insufficient data left in message")
                    : "incorrect binary data format in bind parameter " + std::to_string(i + 1),
                sink);
    return false;
  }
  return true;
}

namespace {

std::vector<ColumnDescription> ColumnsOf(const std::vector<FieldDescription>& fields,
                                         const std::vector<duckdb::LogicalType>& types) {
  std::vector<ColumnDescription> columns;
  columns.reserve(fields.size());
  for (size_t i = 0; i < fields.size() && i < types.size(); i++) {
    columns.push_back(ColumnDescription{fields[i].name, types[i]});
  }
  return columns;
}

std::vector<FieldDescription> FieldsOfColumns(const std::vector<ColumnDescription>& columns) {
  std::vector<FieldDescription> fields;
  fields.reserve(columns.size());
  for (const auto& column : columns) {
    fields.push_back(MakeFieldDescription(column.name, column.type));
  }
  return fields;
}

}

bool Session::CheckBinaryResults(const Statement& statement,
                                 const std::vector<ColumnDescription>& columns,
                                 const std::vector<int16_t>& result_formats, MessageSink& sink) {
  if (result_formats.size() > 1 && result_formats.size() != columns.size()) {
    ReportError(sqlstate::PROTOCOL_VIOLATION,
                ResultFormatCountMessage(result_formats.size(), columns.size()), sink);
    return false;
  }
  for (size_t i = 0; statement.returns_rows && i < columns.size(); i++) {
    const int16_t format = ResultFormatAt(result_formats, i);
    if (format == FORMAT_TEXT) {
      continue;
    }
    if (!IsFormatCode(format)) {
      ReportError(sqlstate::INVALID_PARAMETER_VALUE, UnsupportedFormatCode(format), sink);
      return false;
    }
    if (!SupportsBinaryLogicalType(columns[i].type)) {
      ReportError(sqlstate::UNDEFINED_FUNCTION,
                  "no binary output function available for type " +
                      BinaryTypeLabel(MapLogicalType(columns[i].type).oid),
                  sink);
      return false;
    }
  }
  return true;
}

std::string Session::StatementTag(const Statement& statement, duckdb::idx_t rows_changed,
                                  duckdb::idx_t rows_returned) {
  return StatementCommandTag(statement.text, statement.handle->GetStatementType(), rows_changed,
                             rows_returned);
}

bool Session::AppendResultRow(Buffer& out, ResultStream& stream,
                              const std::vector<ColumnDescription>& columns,
                              const std::vector<int16_t>& result_formats, duckdb::idx_t row,
                              std::string& error) const {
  const size_t row_start = AppendDataRowHeader(out, columns.size());
  for (size_t column = 0; column < columns.size(); column++) {
    std::string column_error;
    if (ResultFormatAt(result_formats, column) == FORMAT_BINARY) {
      if (!AppendValueBinary(out, stream, columns[column].type, {column, row}, column_error)) {
        error = "column \"" + columns[column].name + "\": " + column_error;
        return false;
      }
    } else if (!AppendValueText(out, stream, columns[column].type, {column, row},
                                *connection_.context, ExtraFloatDigits(), column_error)) {
      error = "column \"" + columns[column].name + "\": " + column_error;
      return false;
    }
  }
  EndMessage(out, row_start);
  return true;
}

SkippedCreation Session::RunNonRowStatement(Statement& statement,
                                            duckdb::vector<duckdb::Value>& values,
                                            MessageSink& sink) {
  auto result = statement.handle->Execute(values);
  if (Failed(result.get())) {
    ReportError(DescribeFailure(result.get()), sink);
    return SkippedCreation::kFailed;
  }
  duckdb::idx_t changed = 0;
  bool skipped = false;
  if (result->GetStatementProperties().return_type == duckdb::StatementReturnType::CHANGED_ROWS &&
      result->ColumnCount() > 0) {
    if (result->RowCount() > 0) {
      changed = static_cast<duckdb::idx_t>(FirstValue(*result).GetValue<int64_t>());
    } else {
      skipped = true;
    }
  }
  if (!skipped) {
    for (const auto& table : statement.tables_at_commit) {
      temp_tables_at_commit_.push_back(table);
    }
  }
  const std::string tag = StatementTag(statement, changed, 0);
  if (!skipped) {
    AppendCommandComplete(out_, tag);
    return SkippedCreation::kNotSkipped;
  }
  const std::string name = CreatedObjectLeafName(statement.sql);
  AppendNoticeResponse(out_, {SEVERITY_NOTICE, sqlstate::DUPLICATE_TABLE,
                              name.empty() ? std::string("relation already exists, skipping")
                                           : "relation \"" + name + "\" already exists, skipping"});
  if (EqualFold(StatementWord(statement.sql, 0), "SELECT")) {
    AppendRowDescription(out_, FieldsWithResultFormats(statement.fields, {}));
  }
  AppendCommandComplete(out_, tag);
  return SkippedCreation::kSkipped;
}

bool Session::RunStatement(Statement& statement, duckdb::vector<duckdb::Value>& values,
                           const std::vector<int16_t>& result_formats, MessageSink& sink) {
  const duckdb::StatementType statement_type = statement.handle->GetStatementType();
  if (RefuseWriteInReadOnlyTransaction(statement_type, statement.writes, statement.sql, sink)) {
    NoteStatement(statement_type, statement.text, false);
    return false;
  }
  if (!statement.returns_rows) {
    const SkippedCreation skipped = RunNonRowStatement(statement, values, sink);
    if (skipped == SkippedCreation::kFailed) {
      NoteStatement(statement_type, statement.text, false);
      return false;
    }
    ApplyDomainChanges(statement);
    NoteStatement(statement_type, statement.text, true);
    return true;
  }
  if (!statement.metadata_deferred) {
    if (!CheckBinaryResults(statement, ColumnsOf(statement.fields, statement.field_types),
                            result_formats, sink)) {
      NoteStatement(statement_type, statement.text, false);
      return false;
    }
    AppendRowDescription(out_, FieldsWithResultFormats(statement.fields, result_formats));
  }

  ResultStream stream;
  std::vector<ColumnDescription> columns;
  std::optional<FailureReport> stream_failure;
  if (const auto failure = stream.Start(*statement.handle, values, columns)) {
    NoteStatement(statement_type, statement.text, false);
    ReportError(failure->sqlstate, failure->message, sink);
    return false;
  }
  if (statement.metadata_deferred) {
    if (!CheckBinaryResults(statement, columns, result_formats, sink)) {
      NoteStatement(statement_type, statement.text, false);
      return false;
    }
    AppendRowDescription(out_, FieldsWithResultFormats(FieldsOfColumns(columns), result_formats));
  }
  duckdb::idx_t row_count = 0;
  while (stream.Next(stream_failure)) {
    for (duckdb::idx_t row = 0; row < stream.Rows(); row++) {
      const size_t row_offset = out_.Size();
      std::string row_error;
      if (!AppendResultRow(out_, stream, columns, result_formats, row, row_error)) {
        out_.Data().resize(row_offset);
        NoteStatement(statement_type, statement.text, false);
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED, row_error, sink);
        return false;
      }
      row_count++;
      if (ReplyBufferFull(out_.Size())) {
        FlushPending(sink);
      }
    }
  }
  if (stream_failure.has_value()) {
    NoteStatement(statement_type, statement.text, false);
    ReportError(stream_failure->sqlstate, stream_failure->message, sink);
    return false;
  }
  ApplyDomainChanges(statement);
  AppendCommandComplete(out_, StatementTag(statement, stream.RowsChanged(), row_count));
  NoteStatement(statement_type, statement.text, true);
  return true;
}

TransactionState NextTransactionState(TransactionState current, duckdb::StatementType type,
                                      const StatementText& text, bool succeeded) {
  if (!succeeded) {
    if (current != TransactionState::Idle && text.IsTransactionEnd() && !text.IsRollbackEnd()) {
      return TransactionState::Idle;
    }
    return current == TransactionState::InTransaction ? TransactionState::Failed : current;
  }
  if (text.IsTransactionBegin() || text.IsRollbackToSavepoint()) {
    return TransactionState::InTransaction;
  }
  if (type != duckdb::StatementType::TRANSACTION_STATEMENT || !text.IsTransactionEnd()) {
    return current;
  }
  return text.IsTransactionChain() ? TransactionState::InTransaction : TransactionState::Idle;
}

void Session::NoteStatement(duckdb::StatementType type, const StatementText& text, bool succeeded) {
  const TransactionState previous = state_;
  state_ = NextTransactionState(state_, type, text, succeeded);
  const bool failed_commit_end =
      !succeeded && type == duckdb::StatementType::TRANSACTION_STATEMENT &&
      text.IsTransactionEnd() && !text.IsRollbackEnd() && previous != TransactionState::Idle;
  const bool transaction_end = (succeeded && type == duckdb::StatementType::TRANSACTION_STATEMENT &&
                                text.IsTransactionEnd()) ||
                               failed_commit_end;
  if (transaction_end) {
    RestoreTransactionSettings(text.IsRollbackEnd() || failed_commit_end);
  }
  const bool rollback_end =
      type == duckdb::StatementType::TRANSACTION_STATEMENT && text.IsRollbackEnd();
  const bool begins_transaction =
      state_ == TransactionState::InTransaction &&
      (previous == TransactionState::Idle || (transaction_end && !rollback_end));
  if (begins_transaction) {
    transaction_read_only_ = EqualFold(SessionSetting("default_transaction_read_only"), "on");
  }
  if (previous != TransactionState::Idle && state_ == TransactionState::Idle) {
    portals_.clear();
  }
  if (transaction_end) {
    if (text.IsRollbackEnd() || failed_commit_end) {
      RevertDomainChanges();
      temp_tables_at_commit_.clear();
    } else {
      CommitDomainChanges();
    }
  }
  if (state_ == TransactionState::Idle) {
    DropTempTablesAtCommit();
  }
}

void Session::ApplyDomainChanges(Statement& statement) {
  for (const DomainChange& change : statement.domain_changes) {
    const std::optional<std::string> previous = domains_.Apply(change);
    if (state_ == TransactionState::InTransaction) {
      domain_undo_.push_back(DomainUndo{change, previous});
    }
  }
  statement.domain_changes.clear();
}

void Session::RevertDomainChanges() {
  for (auto& undo : std::ranges::reverse_view(domain_undo_)) {
    domains_.Revert(undo.change, undo.previous);
  }
  domain_undo_.clear();
}

void Session::CommitDomainChanges() {
  domain_undo_.clear();
}

void Session::DropTempTablesAtCommit() {
  if (temp_tables_at_commit_.empty()) {
    return;
  }
  const std::vector<TempTableAtCommit> tables = std::move(temp_tables_at_commit_);
  temp_tables_at_commit_.clear();
  for (const auto& table : tables) {
    const std::string target = "temp.main." + duckdb::SQLQuotedIdentifier::ToString(table.name);
    const std::string sql = table.drop ? "DROP TABLE IF EXISTS " + target : "DELETE FROM " + target;
    auto result = connection_.Query(sql);
    if (Failed(result.get())) {
      const FailureReport report = DescribeFailure(result.get());
      AppendNoticeResponse(out_, {SEVERITY_NOTICE, sqlstate::WARNING, report.message});
    }
  }
}

void Session::DiscardSessionState() {
  statements_.clear();
  portals_.clear();
  RevertDomainChanges();
  temp_tables_at_commit_.clear();
}

void Session::ReportError(std::string_view message, duckdb::ExceptionType type, MessageSink& sink) {
  ReportError(SqlStateFor(type, message), message, sink);
}

void Session::ReportFatal(std::string_view message, duckdb::ExceptionType type, MessageSink& sink) {
  ReportFatal(SqlStateFor(type, message), message, sink);
}

void Session::ReportFatal(std::string_view sqlstate, std::string_view message, MessageSink& sink) {
  AppendErrorResponse(out_, {SEVERITY_FATAL, sqlstate, message});
  internal::SendReply(out_, sink);
}

void Session::ReportFatal(const FailureReport& report, MessageSink& sink) {
  ReportFatal(report.sqlstate, report.message, sink);
}

bool Session::RunStartupSql(const std::string& sql, MessageSink& sink) {
  auto result = connection_.Query(sql);
  if (Failed(result.get())) {
    ReportFatal(DescribeFailure(result.get()), sink);
    return false;
  }
  return true;
}

void Session::ReportError(std::string_view sqlstate, std::string_view message, MessageSink& sink) {
  AppendErrorResponse(out_, {SEVERITY_ERROR, sqlstate, message});
  internal::SendReply(out_, sink);
  if (state_ == TransactionState::InTransaction) {
    state_ = TransactionState::Failed;
  }
}

void Session::ReportError(const FailureReport& report, MessageSink& sink) {
  ReportError(report.sqlstate, report.message, sink);
}

}
