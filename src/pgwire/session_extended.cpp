#include "pgwire/session.hpp"

#include <cstddef>
#include <cstdint>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/typedefs.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "command_tag.hpp"
#include "pgwire/copy.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/values.hpp"
#include "session_internal.hpp"

namespace hyleon::pgwire {

namespace {

std::optional<std::string> CapacityError(size_t count, std::string_view objects, size_t limit) {
  if (count < limit) {
    return std::nullopt;
  }
  return "session already holds the maximum of " + std::to_string(limit) + " " +
         std::string(objects);
}

}

Session::StatementPtr Session::FindStatement(std::string_view name, MessageSink& sink) {
  const auto entry = statements_.find(name);
  if (entry == statements_.end()) {
    ReportError(sqlstate::INVALID_SQL_STATEMENT_NAME, "prepared statement does not exist", sink);
    extended_failed_ = true;
    return nullptr;
  }
  return entry->second;
}

Session::PortalPtr Session::FindPortal(std::string_view name, MessageSink& sink) {
  const auto entry = portals_.find(name);
  if (entry == portals_.end()) {
    ReportError(sqlstate::INVALID_CURSOR_NAME, "portal does not exist", sink);
    extended_failed_ = true;
    return nullptr;
  }
  return entry->second;
}

void Session::FailExtended(std::string_view sqlstate, std::string_view message, MessageSink& sink) {
  ReportError(sqlstate, message, sink);
  extended_failed_ = true;
}

void Session::Parse(const ParseMessage& message, MessageSink& sink) {
  if (RefuseInFailedTransaction(sink)) {
    return;
  }
  const bool replaces_statement = statements_.find(message.name) != statements_.end();
  if (!message.name.empty() && replaces_statement) {
    FailExtended(sqlstate::DUPLICATE_PREPARED_STATEMENT,
                 "prepared statement \"" + message.name + "\" already exists", sink);
    return;
  }
  if (!replaces_statement) {
    if (const auto capacity =
            CapacityError(statements_.size(), "prepared statements", MAX_PREPARED_STATEMENTS)) {
      FailExtended(sqlstate::PROGRAM_LIMIT_EXCEEDED, *capacity, sink);
      return;
    }
  }
  CopySyntax copy_syntax;
  CopyError copy_error;
  const CopyParseOutcome copy_outcome = ParseCopyStatement(message.sql, copy_syntax, copy_error);
  if (copy_outcome == CopyParseOutcome::Rejected) {
    FailExtended(copy_error.sqlstate, copy_error.message, sink);
    return;
  }
  Statement statement;
  if (copy_outcome == CopyParseOutcome::Accepted) {
    statement.sql = message.sql;
    statement.text = StatementText(message.sql);
    statement.copy_syntax = std::move(copy_syntax);
    statement.copy_out = statement.copy_syntax.statement.direction == CopyDirection::ToStdout ||
                         statement.copy_syntax.statement.direction == CopyDirection::ToFile;
    statement.copy_in = statement.copy_syntax.statement.direction == CopyDirection::FromStdin ||
                        statement.copy_syntax.statement.direction == CopyDirection::FromFile;
  } else if (const SessionOptionPlan plan = PlanSessionOption(message.sql); plan.handled) {
    statement.sql = message.sql;
    statement.text = StatementText(message.sql);
    statement.session_variable = true;
    statement.returns_rows = plan.returns_rows;
    statement.fields = plan.fields;
  } else if (PrepareMaintenanceStatement(message.sql, statement)) {
  } else if (!PrepareStatement(StatementText(message.sql), statement, sink)) {
    extended_failed_ = true;
    return;
  }
  statement.text = StatementText(statement.sql);
  for (size_t i = 0; i < statement.param_oids.size() && i < message.param_oids.size(); i++) {
    if (message.param_oids[i] != 0) {
      statement.param_oids[i] = message.param_oids[i];
    }
  }
  statements_[message.name] = std::make_shared<Statement>(std::move(statement));
  if (message.name.empty()) {
    portals_.erase(std::string());
  }
  AppendParseComplete(out_);
  internal::SendReply(out_, sink);
}

bool Session::ValidateBind(const Statement& statement, const BindMessage& message,
                           MessageSink& sink) {
  if (message.params.size() != statement.param_oids.size()) {
    FailExtended(sqlstate::PROTOCOL_VIOLATION,
                 "bind message supplies the wrong number of parameters", sink);
    return false;
  }
  const size_t param_count = message.params.size();
  if (message.param_formats.size() > 1 && message.param_formats.size() != param_count) {
    FailExtended(sqlstate::PROTOCOL_VIOLATION,
                 "bind message has " + std::to_string(message.param_formats.size()) +
                     " parameter formats but " + std::to_string(param_count) + " parameters",
                 sink);
    return false;
  }
  const size_t column_count = statement.returns_rows ? statement.fields.size() : 0;
  if (!statement.metadata_deferred && message.result_formats.size() > 1 &&
      message.result_formats.size() != column_count) {
    FailExtended(sqlstate::PROTOCOL_VIOLATION,
                 ResultFormatCountMessage(message.result_formats.size(), column_count), sink);
    return false;
  }
  for (const int16_t format : message.param_formats) {
    if (!IsFormatCode(format)) {
      FailExtended(sqlstate::INVALID_PARAMETER_VALUE, UnsupportedFormatCode(format), sink);
      return false;
    }
  }
  for (const int16_t format : message.result_formats) {
    if (!IsFormatCode(format)) {
      FailExtended(sqlstate::INVALID_PARAMETER_VALUE, UnsupportedFormatCode(format), sink);
      return false;
    }
  }
  return true;
}

bool Session::RefuseInFailedTransaction(MessageSink& sink) {
  if (state_ != TransactionState::Failed) {
    return false;
  }
  FailExtended(sqlstate::IN_FAILED_SQL_TRANSACTION, ABORTED_TRANSACTION_MESSAGE, sink);
  return true;
}

void Session::Bind(const BindMessage& message, MessageSink& sink) {
  if (RefuseInFailedTransaction(sink)) {
    return;
  }
  const StatementPtr statement = FindStatement(message.statement, sink);
  if (statement == nullptr) {
    return;
  }
  duckdb::vector<duckdb::Value> ignored_values;
  const bool replaces_unnamed_portal =
      message.portal.empty() && portals_.find(message.portal) != portals_.end();
  if (!message.portal.empty() && portals_.find(message.portal) != portals_.end()) {
    FailExtended(sqlstate::DUPLICATE_CURSOR, "cursor \"" + message.portal + "\" already exists",
                 sink);
    return;
  }
  if (!ValidateBind(*statement, message, sink)) {
    return;
  }
  if (replaces_unnamed_portal &&
      !DecodeBindParameters(*statement, message.params, ignored_values, sink)) {
    return;
  }
  if (portals_.find(message.portal) == portals_.end()) {
    if (const auto capacity = CapacityError(portals_.size(), "portals", MAX_PORTALS)) {
      FailExtended(sqlstate::PROGRAM_LIMIT_EXCEEDED, *capacity, sink);
      return;
    }
  }
  Portal portal;
  portal.statement_name = message.statement;
  portal.statement = statement;
  if (!DecodeBindParameters(*statement, message.params, portal.values, sink)) {
    extended_failed_ = true;
    return;
  }
  portal.result_formats = message.result_formats;
  portals_[message.portal] = std::make_shared<Portal>(std::move(portal));
  AppendBindComplete(out_);
  internal::SendReply(out_, sink);
}

void Session::Describe(const DescribeMessage& message, MessageSink& sink) {
  if (RefuseInFailedTransaction(sink)) {
    return;
  }
  StatementPtr statement;
  const std::vector<int16_t>* result_formats = nullptr;
  if (message.target == 'S') {
    statement = FindStatement(message.name, sink);
    if (statement == nullptr) {
      return;
    }
  } else {
    const PortalPtr portal = FindPortal(message.name, sink);
    if (portal == nullptr) {
      return;
    }
    result_formats = &portal->result_formats;
    statement = portal->statement;
  }

  if (statement->metadata_deferred) {
    FailExtended(sqlstate::FEATURE_NOT_SUPPORTED, DeferredMetadataMessage(), sink);
    return;
  }
  if (message.target == 'S') {
    AppendParameterDescription(out_, statement->param_oids);
  }
  if (statement->returns_rows) {
    if (result_formats == nullptr) {
      AppendRowDescription(out_, statement->fields);
    } else {
      AppendRowDescription(out_, FieldsWithResultFormats(statement->fields, *result_formats));
    }
  } else {
    AppendNoData(out_);
  }
  internal::SendReply(out_, sink);
}

void Session::Execute(const ExecuteMessage& message, MessageSink& sink) {
  if (RefuseInFailedTransaction(sink)) {
    return;
  }
  if (message.max_rows < 0) {
    FailExtended(
        sqlstate::PROTOCOL_VIOLATION,
        "Execute message row limit must not be negative: " + std::to_string(message.max_rows),
        sink);
    return;
  }
  const PortalPtr portal = FindPortal(message.portal, sink);
  if (portal == nullptr) {
    return;
  }
  if (portal->failed) {
    FailExtended(sqlstate::INVALID_CURSOR_NAME, "portal does not exist", sink);
    return;
  }
  const StatementPtr statement = portal->statement;
  if (!RejectIfFailedTransaction(statement->text, sink)) {
    extended_failed_ = true;
    return;
  }
  if (!portal->started && SkipRedundantTransactionControl(statement->text)) {
    portal->started = true;
    portal->exhausted = true;
    return;
  }
  if (statement->copy_out || statement->copy_in) {
    if (portal->exhausted) {
      AppendCommandComplete(out_, RowCountTag("COPY", 0));
      return;
    }
    portal->started = true;
    portal->exhausted = true;
    if (TryStartCopy(statement->copy_syntax.statement, statement->sql, true, sink) !=
        CopyOutcome::kHandled) {
      extended_failed_ = true;
    }
    return;
  }
  if (!portal->started && TrySkippedDdl(statement->text)) {
    portal->started = true;
    portal->exhausted = true;
    return;
  }
  if (statement->maintenance) {
    if (portal->started) {
      if (portal->exhausted) {
        AppendCommandComplete(out_, statement->maintenance_command_tag);
        return;
      }
      if (!DrainVariableRows(*portal, message.max_rows, sink,
                             statement->maintenance_command_tag)) {
        portal->failed = true;
        extended_failed_ = true;
      }
      return;
    }
    if (state_ != TransactionState::Idle) {
      NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, statement->text, false);
      ReportError(sqlstate::FEATURE_NOT_SUPPORTED,
                  "maintenance statements must run under autocommit", sink);
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    if (ReadOnlyTransaction()) {
      NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, statement->text, false);
      ReportError(sqlstate::READ_ONLY_SQL_TRANSACTION,
                  "cannot execute maintenance statements in a read-only transaction", sink);
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    if (options_.maintenance_handler == nullptr) {
      ReportError(sqlstate::INTERNAL_ERROR, "maintenance handler is not configured", sink);
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    MaintenanceOutcome outcome;
    try {
      outcome = options_.maintenance_handler->Execute(statement->sql, CurrentCatalog());
    } catch (const std::exception& error) {
      NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, statement->text, false);
      ReportError(DescribeFailure(error, "maintenance statement failed"), sink);
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    if (!outcome.ok) {
      NoteStatement(duckdb::StatementType::EXTENSION_STATEMENT, statement->text, false);
      ReportError(outcome.sqlstate.empty() ? sqlstate::INTERNAL_ERROR : outcome.sqlstate,
                  outcome.message, sink);
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    portal->started = true;
    const std::string_view command_tag = outcome.command_tag.empty()
                                             ? std::string_view(statement->maintenance_command_tag)
                                             : std::string_view(outcome.command_tag);
    if (!outcome.returns_rows) {
      portal->exhausted = true;
      AppendCommandComplete(out_, command_tag);
      return;
    }
    portal->variable_rows = std::move(outcome.rows);
    if (!DrainVariableRows(*portal, message.max_rows, sink, command_tag)) {
      portal->failed = true;
      extended_failed_ = true;
    }
    return;
  }
  if (statement->session_variable) {
    if (portal->started) {
      if (portal->exhausted) {
        AppendCommandComplete(out_, SessionVariableTag(statement->text));
        return;
      }
      if (!DrainVariableRows(*portal, message.max_rows, sink)) {
        portal->failed = true;
        extended_failed_ = true;
      }
      return;
    }
    std::vector<std::vector<std::string>> variable_rows;
    const SessionStatementOutcome outcome = TrySessionOption(statement->sql, sink, &variable_rows);
    if (outcome == SessionStatementOutcome::kFailed) {
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    if (outcome == SessionStatementOutcome::kHandled) {
      portal->started = true;
      if (!statement->returns_rows) {
        portal->exhausted = true;
        return;
      }
      portal->variable_rows = std::move(variable_rows);
      if (!DrainVariableRows(*portal, message.max_rows, sink)) {
        portal->failed = true;
        extended_failed_ = true;
      }
      return;
    }
    if (!PrepareStatement(statement->text, *statement, sink)) {
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    statement->session_variable = false;
  }
  if (!RunPortal(*portal, *statement, message.max_rows, sink)) {
    portal->failed = true;
    extended_failed_ = true;
  }
}

void Session::CloseObject(const CloseMessage& message, MessageSink& sink) {
  if (RefuseInFailedTransaction(sink)) {
    return;
  }
  if (message.target == 'S') {
    statements_.erase(message.name);
    for (auto portal = portals_.begin(); portal != portals_.end();) {
      if (portal->second->statement_name == message.name) {
        portal = portals_.erase(portal);
      } else {
        ++portal;
      }
    }
  } else {
    portals_.erase(message.name);
  }
  AppendCloseComplete(out_);
  internal::SendReply(out_, sink);
}

bool Session::StartPortal(Portal& portal, Statement& statement,
                          duckdb::StatementType statement_type, MessageSink& sink) {
  portal.started = true;
  if (!statement.returns_rows) {
    const SkippedCreation skipped = RunNonRowStatement(statement, portal.values, sink);
    const bool ok = skipped != SkippedCreation::kFailed;
    if (ok) {
      ApplyDomainChanges(statement);
    }
    NoteStatement(statement_type, statement.text, ok);
    portal.exhausted = true;
    return ok;
  }
  portal.stream = std::make_unique<ResultStream>();
  if (const auto failure = portal.stream->Start(*statement.handle, portal.values, portal.columns)) {
    NoteStatement(statement_type, statement.text, false);
    ReportError(failure->sqlstate, failure->message, sink);
    portal.exhausted = true;
    return false;
  }
  return true;
}

bool Session::FillPortalRows(Portal& portal, Statement& statement,
                             duckdb::StatementType statement_type, int32_t max_rows,
                             MessageSink& sink, duckdb::idx_t& fetched, bool& suspended) {
  bool formats_checked = false;
  while (true) {
    if (portal.rows_sent_in_chunk >= portal.stream->Rows()) {
      std::optional<FailureReport> stream_failure;
      if (ReplyBufferFull(out_.Size())) {
        FlushPending(sink);
      }
      if (!portal.stream->Next(stream_failure)) {
        if (stream_failure.has_value()) {
          ReportError(stream_failure->sqlstate, stream_failure->message, sink);
          NoteStatement(statement_type, statement.text, false);
          portal.exhausted = true;
          return false;
        }
        return true;
      }
      portal.rows_sent_in_chunk = 0;
      if (portal.stream->Rows() == 0) {
        continue;
      }
    }
    while (portal.rows_sent_in_chunk < portal.stream->Rows()) {
      if (max_rows > 0 && fetched >= static_cast<duckdb::idx_t>(max_rows)) {
        suspended = true;
        return true;
      }
      if (!formats_checked) {
        formats_checked = true;
        if (!CheckBinaryResults(statement, portal.columns, portal.result_formats, sink)) {
          NoteStatement(statement_type, statement.text, false);
          portal.exhausted = true;
          return false;
        }
      }
      const size_t row_offset = out_.Size();
      std::string row_error;
      if (!AppendResultRow(out_, *portal.stream, portal.columns, portal.result_formats,
                           portal.rows_sent_in_chunk, row_error)) {
        out_.Data().resize(row_offset);
        NoteStatement(statement_type, statement.text, false);
        portal.exhausted = true;
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED, row_error, sink);
        return false;
      }
      portal.rows_sent_in_chunk++;
      fetched++;
      if (ReplyBufferFull(out_.Size())) {
        FlushPending(sink);
      }
    }
    if (suspended) {
      return true;
    }
  }
}

bool Session::DrainVariableRows(Portal& portal, int32_t max_rows, MessageSink& sink,
                                 std::string_view command_tag) {
  const size_t total = portal.variable_rows.size();
  size_t fetched = 0;
  while (portal.variable_rows_sent < total) {
    if (max_rows > 0 && fetched >= static_cast<size_t>(max_rows)) {
      AppendPortalSuspended(out_);
      return true;
    }
    const std::vector<std::string>& row = portal.variable_rows[portal.variable_rows_sent];
    std::vector<std::string_view> fields;
    fields.reserve(row.size());
    for (const std::string& field : row) {
      fields.emplace_back(field);
    }
    std::string error;
    if (!AppendRowTextFields(out_, fields, error)) {
      ReportError(sqlstate::FEATURE_NOT_SUPPORTED, error, sink);
      portal.exhausted = true;
      return false;
    }
    portal.variable_rows_sent++;
    fetched++;
    if (ReplyBufferFull(out_.Size())) {
      FlushPending(sink);
    }
  }
  portal.exhausted = true;
  portal.variable_rows.clear();
  AppendCommandComplete(out_, command_tag);
  return true;
}

bool Session::RunPortal(Portal& portal, Statement& statement, int32_t max_rows, MessageSink& sink) {
  const duckdb::StatementType statement_type = statement.handle->GetStatementType();
  if (!portal.started &&
      RefuseWriteInReadOnlyTransaction(statement_type, statement.writes, statement.sql, sink)) {
    NoteStatement(statement_type, statement.text, false);
    portal.failed = true;
    return false;
  }
  if (!portal.started && !StartPortal(portal, statement, statement_type, sink)) {
    portal.failed = true;
    return false;
  }
  if (portal.exhausted) {
    AppendCommandComplete(out_, StatementTag(statement, 0, 0));
    return true;
  }

  duckdb::idx_t fetched = 0;
  bool suspended = false;
  if (!FillPortalRows(portal, statement, statement_type, max_rows, sink, fetched, suspended)) {
    portal.failed = true;
    return false;
  }
  if (suspended) {
    AppendPortalSuspended(out_);
    return true;
  }
  portal.exhausted = true;
  portal.stream.reset();
  ApplyDomainChanges(statement);
  AppendCommandComplete(out_, StatementTag(statement, 0, fetched));
  NoteStatement(statement_type, statement.text, true);
  return true;
}

}
