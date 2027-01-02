#include "hyleon/pgwire/session.hpp"

#include <algorithm>
#include <cctype>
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

#include "detail/command_tag.hpp"
#include "detail/session_helpers.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

namespace {

bool IsEmptyQuerySql(std::string_view sql) {
  return std::ranges::all_of(sql, [](char value) {
    const auto character = static_cast<unsigned char>(value);
    return character == ';' || std::isspace(character) != 0;
  });
}

std::optional<std::string> CapacityError(size_t count, std::string_view objects, size_t limit) {
  if (count < limit) {
    return std::nullopt;
  }
  return "session already holds the maximum of " + std::to_string(limit) + " " +
         std::string(objects);
}

}  // namespace

Session::StatementPtr Session::FindStatement(std::string_view name, MessageSink& sink) {
  const auto entry = statements_.find(name);
  if (entry == statements_.end()) {
    ReportError(hyleon::common::kInvalidSqlStatementName, "prepared statement does not exist",
                sink);
    extended_failed_ = true;
    return nullptr;
  }
  return entry->second;
}

Session::PortalPtr Session::FindPortal(std::string_view name, MessageSink& sink) {
  const auto entry = portals_.find(name);
  if (entry == portals_.end()) {
    ReportError(hyleon::common::kInvalidCursorName, "portal does not exist", sink);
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
    FailExtended(hyleon::common::kDuplicatePreparedStatement,
                 "prepared statement \"" + message.name + "\" already exists", sink);
    return;
  }
  if (!replaces_statement) {
    if (const auto capacity =
            CapacityError(statements_.size(), "prepared statements", kMaxPreparedStatements)) {
      FailExtended(hyleon::common::kProgramLimitExceeded, *capacity, sink);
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
  if (copy_syntax.accepted &&
      (copy_syntax.statement.direction == CopyDirection::ToFile ||
       copy_syntax.statement.direction == CopyDirection::FromFile) &&
      !CopyFileAccessAllowed(*connection_.context)) {
    FailExtended(hyleon::common::kInsufficientPrivilege,
                 "permission denied: COPY to or from a server file requires a superuser", sink);
    return;
  }
  Statement statement;
  if (IsEmptyQuerySql(message.sql)) {
    statement.sql = message.sql;
    statement.empty_query = true;
    statements_[message.name] = std::make_shared<Statement>(std::move(statement));
    if (message.name.empty()) {
      portals_.erase(std::string());
    }
    AppendParseComplete(out_);
    SendReply(out_, sink);
    return;
  }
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
  SendReply(out_, sink);
}

bool Session::ValidateBind(const Statement& statement, const BindMessage& message,
                           MessageSink& sink) {
  if (message.params.size() != statement.param_oids.size()) {
    FailExtended(hyleon::common::kProtocolViolation,
                 "bind message supplies the wrong number of parameters", sink);
    return false;
  }
  const size_t param_count = message.params.size();
  if (message.param_formats.size() > 1 && message.param_formats.size() != param_count) {
    FailExtended(hyleon::common::kProtocolViolation,
                 "bind message has " + std::to_string(message.param_formats.size()) +
                     " parameter formats but " + std::to_string(param_count) + " parameters",
                 sink);
    return false;
  }
  const size_t column_count = statement.returns_rows ? statement.fields.size() : 0;
  if (!statement.metadata_deferred && message.result_formats.size() > 1 &&
      message.result_formats.size() != column_count) {
    FailExtended(hyleon::common::kProtocolViolation,
                 ResultFormatCountMessage(message.result_formats.size(), column_count), sink);
    return false;
  }
  for (const int16_t format : message.param_formats) {
    if (!IsFormatCode(format)) {
      FailExtended(hyleon::common::kInvalidParameterValue, UnsupportedFormatCode(format), sink);
      return false;
    }
  }
  for (const int16_t format : message.result_formats) {
    if (!IsFormatCode(format)) {
      FailExtended(hyleon::common::kInvalidParameterValue, UnsupportedFormatCode(format), sink);
      return false;
    }
  }
  return true;
}

bool Session::RefuseInFailedTransaction(MessageSink& sink) {
  if (state_ != TransactionState::Failed) {
    return false;
  }
  FailExtended(hyleon::common::kInFailedSqlTransaction, kAbortedTransactionMessage, sink);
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
    FailExtended(hyleon::common::kDuplicateCursor,
                 "cursor \"" + message.portal + "\" already exists", sink);
    return;
  }
  if (!ValidateBind(*statement, message, sink)) {
    return;
  }
  if (replaces_unnamed_portal &&
      !DecodeBindParameters(*statement, message.params, ignored_values, sink)) {
    extended_failed_ = true;
    return;
  }
  if (portals_.find(message.portal) == portals_.end()) {
    if (const auto capacity = CapacityError(portals_.size(), "portals", kMaxPortals)) {
      FailExtended(hyleon::common::kProgramLimitExceeded, *capacity, sink);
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
  SendReply(out_, sink);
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
    FailExtended(hyleon::common::kFeatureNotSupported, DeferredMetadataMessage(), sink);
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
  SendReply(out_, sink);
}

void Session::Execute(const ExecuteMessage& message, MessageSink& sink) {
  if (RefuseInFailedTransaction(sink)) {
    return;
  }
  if (message.max_rows < 0) {
    FailExtended(
        hyleon::common::kProtocolViolation,
        "Execute message row limit must not be negative: " + std::to_string(message.max_rows),
        sink);
    return;
  }
  const PortalPtr portal = FindPortal(message.portal, sink);
  if (portal == nullptr) {
    return;
  }
  if (portal->failed) {
    FailExtended(hyleon::common::kInvalidCursorName, "portal does not exist", sink);
    return;
  }
  const StatementPtr statement = portal->statement;
  if (!RejectIfFailedTransaction(statement->text, sink)) {
    extended_failed_ = true;
    return;
  }
  if (statement->empty_query) {
    portal->started = true;
    portal->exhausted = true;
    AppendEmptyQueryResponse(out_);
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
        CopyOutcome::Handled) {
      extended_failed_ = true;
    }
    return;
  }
  if (!portal->started && TrySkippedDdl(statement->text)) {
    portal->started = true;
    portal->exhausted = true;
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
    if (outcome == SessionStatementOutcome::Failed) {
      portal->failed = true;
      extended_failed_ = true;
      return;
    }
    if (outcome == SessionStatementOutcome::Handled) {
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
  SendReply(out_, sink);
}

bool Session::StartPortal(Portal& portal, Statement& statement,
                          duckdb::StatementType statement_type, MessageSink& sink) {
  portal.started = true;
  if (!statement.returns_rows) {
    const SkippedCreation skipped = RunNonRowStatement(statement, portal.values, sink);
    const bool ok = skipped != SkippedCreation::Failed;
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
        ReportError(hyleon::common::kFeatureNotSupported, row_error, sink);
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

bool Session::DrainVariableRows(Portal& portal, int32_t max_rows, MessageSink& sink) {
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
      ReportError(hyleon::common::kFeatureNotSupported, error, sink);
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
  AppendCommandComplete(out_, "SHOW");
  return true;
}

bool Session::RunPortal(Portal& portal, Statement& statement, int32_t max_rows, MessageSink& sink) {
  ::hyleon::pgwire::TruncateStatementScope const scope(*connection_.context,
                                                       statement.truncate_statement);
  const duckdb::StatementType statement_type = statement.handle->GetStatementType();
  const bool newly_started = !portal.started;
  if (newly_started &&
      RefuseWriteInReadOnlyTransaction(statement_type, statement.writes, statement.sql, sink)) {
    NoteStatement(statement_type, statement.text, false);
    portal.failed = true;
    return false;
  }
  if (newly_started && !StartPortal(portal, statement, statement_type, sink)) {
    portal.failed = true;
    return false;
  }
  if (portal.exhausted) {
    if (!newly_started) {
      AppendCommandComplete(out_, StatementTag(statement, 0, 0));
    }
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

}  // namespace hyleon::pgwire
