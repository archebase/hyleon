#include <duckdb.h>
#include "hyleon/pgwire/session.hpp"

#include <cctype>
#include <cstddef>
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
#include <new>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../detail/command_tag.hpp"
#include "../detail/session_scan.hpp"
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
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/statement_text.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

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

namespace {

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

bool IsBareTransactionControl(std::string_view sql) {
  size_t pos = 0;
  const std::string_view keyword = NextWord(sql, pos);
  const size_t after_keyword = pos;
  const std::string_view scope = NextWord(sql, pos);
  const bool scoped =
      hyleon::common::EqualFold(scope, "WORK") || hyleon::common::EqualFold(scope, "TRANSACTION");
  if (!scoped) {
    pos = after_keyword;
  }
  if (hyleon::common::EqualFold(keyword, "START") &&
      !(scoped && hyleon::common::EqualFold(scope, "TRANSACTION"))) {
    return false;
  }
  size_t probe = pos;
  if (NextLexeme(sql, probe).kind == SqlLexemeKind::End) {
    return true;
  }
  const bool begin =
      hyleon::common::EqualFold(keyword, "BEGIN") || hyleon::common::EqualFold(keyword, "START");
  if (begin) {
    return false;
  }
  size_t chain_pos = pos;
  if (!hyleon::common::EqualFold(NextLexeme(sql, chain_pos).text, "AND")) {
    return false;
  }
  std::string_view suffix = NextWord(sql, chain_pos);
  if (hyleon::common::EqualFold(suffix, "NO")) {
    suffix = NextWord(sql, chain_pos);
  }
  return hyleon::common::EqualFold(suffix, "CHAIN") &&
         NextLexeme(sql, chain_pos).kind == SqlLexemeKind::End;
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

}

bool Session::SkipRedundantTransactionControl(const StatementText& text) {
  const auto control = text.TransactionControl();
  if (!control.has_value() || !IsBareTransactionControl(text.Text())) {
    return false;
  }
  if (state_ != TransactionState::Idle && control == CommandTagKind::Begin) {
    AppendNoticeResponse(out_, {kSeverityWarning, hyleon::common::kActiveSqlTransaction,
                                "there is already a transaction in progress"});
    AppendCommandComplete(out_, CommandTagOf(CommandTagKind::Begin, 0));
    return true;
  }
  if (state_ == TransactionState::Idle &&
      (control == CommandTagKind::Commit || control == CommandTagKind::Rollback)) {
    AppendNoticeResponse(out_, {kSeverityWarning, hyleon::common::kNoActiveSqlTransaction,
                                "there is no transaction in progress"});
    AppendCommandComplete(out_, CommandTagOf(*control, 0));
    return true;
  }
  return false;
}

void Session::Interrupt() {
  connection_.Interrupt();
}

char Session::StatusByte() const {
  switch (state_) {
    case TransactionState::InTransaction:
      return kTxInTransaction;
    case TransactionState::Failed:
      return kTxFailed;
    case TransactionState::Idle:
    default:
      return kTxIdle;
  }
}

void Session::Flush(MessageSink& sink) {
  ReleaseFreedMemory();
  FlushPending(sink);
}

void Session::FlushPending(MessageSink& sink) {
  SendReply(out_, sink);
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

bool Session::RejectIfFailedTransaction(const StatementText& text, MessageSink& sink) {
  if (state_ != TransactionState::Failed || text.IsTransactionEnd() ||
      text.IsRollbackToSavepoint()) {
    return true;
  }
  ReportError(hyleon::common::kInFailedSqlTransaction, kAbortedTransactionMessage, sink);
  return false;
}

bool Session::ReadOnlyTransaction() const {
  if (state_ != TransactionState::Idle) {
    return transaction_read_only_ ||
           (connection_.context != nullptr && connection_.context->HasActiveTransaction() &&
            connection_.context->ActiveTransaction().IsReadOnly());
  }
  return hyleon::common::EqualFold(SessionSetting("default_transaction_read_only"), "on");
}

bool Session::RefuseWriteInReadOnlyTransaction(duckdb::StatementType type, bool writes,
                                               std::string_view sql, MessageSink& sink) {
  if (!ReadOnlyTransaction() || (!writes && !IsWriteStatement(type))) {
    return false;
  }
  ReportError(hyleon::common::kReadOnlySqlTransaction,
              "cannot execute " + WriteStatementVerb(type, sql) + " in a read-only transaction",
              sink);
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
    transaction_read_only_ =
        hyleon::common::EqualFold(SessionSetting("default_transaction_read_only"), "on");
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
      AppendNoticeResponse(out_, {kSeverityNotice, hyleon::common::kWarning, report.message});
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
  AppendErrorResponse(out_, {kSeverityFatal, sqlstate, message});
  SendReply(out_, sink);
}

void Session::ReportFatal(const FailureReport& report, MessageSink& sink) {
  ReportFatal(report.sqlstate, report.message, sink);
}

void Session::ReportError(std::string_view sqlstate, std::string_view message, MessageSink& sink) {
  AppendErrorResponse(out_, {kSeverityError, sqlstate, message});
  SendReply(out_, sink);
  if (state_ == TransactionState::InTransaction) {
    state_ = TransactionState::Failed;
  }
}

void Session::ReportError(const FailureReport& report, MessageSink& sink) {
  ReportError(report.sqlstate, report.message, sink);
}

}
