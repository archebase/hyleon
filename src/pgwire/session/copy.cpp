#include <duckdb.h>
#include "hyleon/pgwire/session.hpp"

#include <cctype>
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
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "../detail/session_helpers.hpp"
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
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/statement_text.hpp"

using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {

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
  if (session_option == SessionStatementOutcome::Handled) {
    return true;
  }
  if (session_option == SessionStatementOutcome::Failed) {
    return false;
  }
  CopySyntax copy_syntax;
  CopyError copy_error;
  const CopyParseOutcome copy_outcome = ParseCopyStatement(sql, copy_syntax, copy_error);
  if (copy_outcome == CopyParseOutcome::Rejected) {
    ReportError(copy_error.sqlstate, copy_error.message, sink);
    return false;
  }
  if (copy_syntax.accepted &&
      (copy_syntax.statement.direction == CopyDirection::ToFile ||
       copy_syntax.statement.direction == CopyDirection::FromFile) &&
      !CopyFileAccessAllowed(*connection_.context)) {
    ReportError(sqlstate::kInsufficientPrivilege,
                "permission denied: COPY to or from a server file requires a superuser", sink);
    return false;
  }
  if (copy_outcome == CopyParseOutcome::Accepted) {
    const CopyOutcome copy = TryStartCopy(copy_syntax.statement, sql, false, sink);
    if (copy == CopyOutcome::Handled) {
      return true;
    }
    if (copy == CopyOutcome::Failed) {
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

}
