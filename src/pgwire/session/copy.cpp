#include <algorithm>
#include "detail/command_tag.hpp"
#include "detail/copy_start.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/statement_text.hpp"

#include <cerrno>
#include <cstddef>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/sql_identifier.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/main/table_description.hpp>
#include <duckdb/parser/qualified_name.hpp>
#include <fstream>
#include <ios>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/session_helpers.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/types.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

namespace {

std::string CopyErrorSqlState(const CopyError& error) {
  return error.sqlstate.empty() ? std::string(hyleon::common::kIoError) : error.sqlstate;
}

std::unique_ptr<CopyInWriter> StartCopyInWriter(duckdb::Connection& connection,
                                                const CopyRequest& statement,
                                                const std::vector<CopyTargetColumn>& columns,
                                                FailureReport& failure) {
  CopyError error;
  CopyTempFiles files;
  if (!CurrentTempDirectory(connection, files.directory, error)) {
    failure = {.message = std::move(error.message), .sqlstate = std::move(error.sqlstate)};
    return nullptr;
  }
  auto writer = std::make_unique<CopyInWriter>(statement, columns, std::move(files));
  if (!writer->Valid()) {
    failure = {.message = writer->CreationError(),
               .sqlstate = std::string(hyleon::common::kIoError)};
    return nullptr;
  }
  if (!writer->SupportsFormat(error)) {
    failure = {.message = std::move(error.message), .sqlstate = std::move(error.sqlstate)};
    return nullptr;
  }
  return writer;
}

bool ResolveCopyColumnsFromCatalog(duckdb::Connection& connection, const CopyRequest& statement,
                                   std::vector<CopyTargetColumn>& columns) {
  duckdb::QualifiedName qualified;
  std::string parse_error;
  if (!duckdb::QualifiedName::TryParse(statement.source, qualified, parse_error)) {
    return false;
  }
  const auto path_size = qualified.Path().size();
  duckdb::unique_ptr<duckdb::TableDescription> description;
  if (path_size == 1) {
    description = connection.TableInfo(qualified.Name());
  } else if (path_size == 2) {
    description = connection.TableInfo(qualified.Schema(), qualified.Name());
  } else if (path_size == 3) {
    description = connection.TableInfo(qualified.Catalog(), qualified.Schema(), qualified.Name());
  } else {
    return false;
  }
  if (!description || description->columns.empty()) {
    return false;
  }

  const auto append_column = [&](const duckdb::ColumnDefinition& column) {
    CopyTargetColumn target;
    target.name = column.Name().GetIdentifierName();
    target.type = column.Type();
    target.type_oid = MapLogicalType(target.type).oid;
    columns.push_back(std::move(target));
  };
  if (statement.columns.empty()) {
    for (const auto& column : description->columns) {
      append_column(column);
    }
    return true;
  }
  for (const auto& requested : statement.columns) {
    duckdb::QualifiedName column_name;
    if (!duckdb::QualifiedName::TryParse(requested, column_name, parse_error) ||
        column_name.Path().size() != 1) {
      columns.clear();
      return false;
    }
    const auto found = std::find_if(description->columns.begin(), description->columns.end(),
                                    [&](const duckdb::ColumnDefinition& column) {
                                      return column.Name() == column_name.Name();
                                    });
    if (found == description->columns.end()) {
      columns.clear();
      return false;
    }
    append_column(*found);
  }
  return true;
}

bool ProbeCopyInsertPrivilege(duckdb::Connection& connection, const CopyRequest& statement,
                              const std::vector<CopyTargetColumn>& columns,
                              FailureReport& failure) {
  std::string sql = "INSERT INTO " + statement.source;
  if (!statement.columns.empty()) {
    sql += " (" +
           duckdb::StringUtil::Join(statement.columns, ", ",
                                    [](const std::string& column) { return column; }) +
           ")";
  } else {
    std::string names;
    for (size_t index = 0; index < columns.size(); index++) {
      if (index > 0) {
        names += ", ";
      }
      names += duckdb::SQLQuotedIdentifier::ToString(duckdb::Identifier(columns[index].name));
    }
    sql += " (" + names + ")";
  }
  sql += " VALUES (";
  for (size_t index = 0; index < columns.size(); index++) {
    if (index > 0) {
      sql += ", ";
    }
    sql += "NULL";
  }
  sql += ")";
  auto handle = connection.Prepare(sql);
  if (Failed(handle.get())) {
    failure = DescribeFailure(handle.get());
    return false;
  }
  return true;
}

}

Session::CopyOutcome Session::TryStartCopyIn(std::string_view sql, bool extended,
                                             MessageSink& sink) {
  return ParseAndStartCopy(
      sql, [&](const CopyError& error) { ReportError(error.sqlstate, error.message, sink); },
      [&](const CopyRequest& statement) { return StartCopyIn(statement, extended, sink); });
}

Session::CopyOutcome Session::TryStartCopy(const CopyRequest& parsed,
                                           [[maybe_unused]] std::string_view sql, bool extended,
                                           MessageSink& sink) {
  if (parsed.direction == CopyDirection::FromStdin || parsed.direction == CopyDirection::FromFile) {
    return StartCopyIn(parsed, extended, sink);
  }
  if (parsed.direction == CopyDirection::ToStdout || parsed.direction == CopyDirection::ToFile) {
    return StartCopyOut(parsed, sink);
  }
  return CopyOutcome::NotCopy;
}

Session::CopyOutcome Session::StartCopyIn(const CopyRequest& parsed, bool extended,
                                          MessageSink& sink) {
  CopyRequest statement = parsed;
  if (statement.direction != CopyDirection::FromStdin &&
      statement.direction != CopyDirection::FromFile) {
    return CopyOutcome::NotCopy;
  }
  if (statement.direction == CopyDirection::FromFile &&
      !CopyFileAccessAllowed(*connection_.context)) {
    ReportError(hyleon::common::kInsufficientPrivilege,
                "permission denied: COPY FROM a server file requires a superuser", sink);
    return CopyOutcome::Failed;
  }
  if (RefuseWriteInReadOnlyTransaction(duckdb::StatementType::COPY_STATEMENT, true, {}, sink)) {
    return CopyOutcome::Failed;
  }
  std::vector<CopyTargetColumn> columns;
  if (!ResolveCopyColumns(statement, columns, sink)) {
    return CopyOutcome::Failed;
  }
  FailureReport insert_failure;
  if (!ProbeCopyInsertPrivilege(connection_, statement, columns, insert_failure)) {
    ReportError(insert_failure, sink);
    return CopyOutcome::Failed;
  }
  if (statement.direction == CopyDirection::FromFile) {
    return CopyInFromFile(statement, columns, sink);
  }
  auto copy = std::make_unique<CopyIn>();
  copy->statement = std::move(statement);
  copy->columns = std::move(columns);
  FailureReport failure;
  copy->writer = StartCopyInWriter(connection_, copy->statement, copy->columns, failure);
  if (copy->writer == nullptr) {
    ReportError(failure, sink);
    return CopyOutcome::Failed;
  }
  const CopyWireFormat wire_format = copy->statement.options.format == CopyOptions::Format::Binary
                                         ? CopyWireFormat::Binary
                                         : CopyWireFormat::Text;
  AppendCopyInResponse(out_, wire_format, copy->columns.size());
  SendReply(out_, sink);
  copy->extended = extended;
  copy_in_ = std::move(copy);
  return CopyOutcome::Handled;
}

Session::CopyOutcome Session::CopyInFromFile(const CopyRequest& statement,
                                             const std::vector<CopyTargetColumn>& columns,
                                             MessageSink& sink) {
  std::ifstream file(statement.path, std::ios::binary);
  if (!file) {
    ReportError(hyleon::common::kUndefinedFile,
                "could not open file \"" + statement.path + "\" for reading", sink);
    return CopyOutcome::Failed;
  }
  FailureReport failure;
  auto writer = StartCopyInWriter(connection_, statement, columns, failure);
  if (writer == nullptr) {
    ReportError(failure, sink);
    return CopyOutcome::Failed;
  }
  CopyError error;
  std::string chunk(static_cast<size_t>(64) * 1024, '\0');
  CopyError message;
  for (;;) {
    errno = 0;
    file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize read = file.gcount();
    const int read_error = errno;
    const auto requested = static_cast<std::streamsize>(chunk.size());
    if (file.bad() || (file.fail() && !file.eof()) || (read < requested && read_error != 0)) {
      ReportError(hyleon::common::kIoError,
                  "could not read the COPY data from \"" + statement.path + "\"", sink);
      return CopyOutcome::Failed;
    }
    if (read > 0 &&
        !writer->Write(std::string_view(chunk.data(), static_cast<size_t>(read)), message)) {
      ReportError(CopyErrorSqlState(message), message.message, sink);
      return CopyOutcome::Failed;
    }
    if (file.eof()) {
      break;
    }
  }
  if (!writer->Load(connection_, error)) {
    NoteStatement(duckdb::StatementType::COPY_STATEMENT, StatementText(statement.source), false);
    ReportError(error.sqlstate, error.message, sink);
    return CopyOutcome::Failed;
  }
  AppendCommandComplete(out_, RowCountTag("COPY", writer->Rows()));
  NoteStatement(duckdb::StatementType::COPY_STATEMENT, StatementText(statement.source), true);
  return CopyOutcome::Handled;
}

bool Session::ResolveCopyColumns(const CopyRequest& statement,
                                 std::vector<CopyTargetColumn>& columns, MessageSink& sink) {
  if (ResolveCopyColumnsFromCatalog(connection_, statement, columns)) {
    return true;
  }
  std::string sql = "SELECT ";
  if (statement.columns.empty()) {
    sql += "*";
  } else {
    for (size_t i = 0; i < statement.columns.size(); i++) {
      if (i > 0) {
        sql += ", ";
      }
      sql += statement.columns[i];
    }
  }
  sql += " FROM " + statement.source + " LIMIT 0";
  auto handle = connection_.Prepare(sql);
  if (Failed(handle.get())) {
    const FailureReport report = DescribeFailure(handle.get());
    ReportError(report.sqlstate, report.message, sink);
    return false;
  }
  const duckdb::idx_t count = handle->ColumnCount();
  for (duckdb::idx_t i = 0; i < count; i++) {
    CopyTargetColumn column;
    column.name = handle->GetNames()[i].GetIdentifierName();
    column.type = handle->GetTypes()[i];
    column.type_oid = MapLogicalType(column.type).oid;
    columns.push_back(std::move(column));
  }
  return true;
}

bool Session::AppendCopyData(std::string_view chunk) {
  if (copy_in_ == nullptr) {
    return true;
  }
  if (copy_in_->failed) {
    return false;
  }
  CopyError error;
  if (!copy_in_->writer->Write(chunk, error)) {
    copy_in_->failed = true;
    copy_in_->error = std::move(error);
    return false;
  }
  return true;
}

void Session::ReportCopyInFailure(MessageSink& sink) {
  if (copy_in_ == nullptr || !copy_in_->failed || copy_in_->error_reported) {
    return;
  }
  copy_in_->error_reported = true;
  ReportError(CopyErrorSqlState(copy_in_->error), copy_in_->error.message, sink);
}

void Session::EndCopy(MessageSink& sink, bool extended, bool succeeded) {
  if (extended) {
    if (!succeeded) {
      extended_failed_ = true;
    }
    Flush(sink);
    return;
  }
  EndCopyInBatch(sink, succeeded);
}

void Session::FinishCopyIn(MessageSink& sink) {
  const std::unique_ptr<CopyIn> copy = std::move(copy_in_);
  copy_in_ = nullptr;
  if (copy == nullptr) {
    return;
  }
  bool failed = copy->failed;
  std::string error_state;
  std::string error_message;
  if (failed) {
    error_state = CopyErrorSqlState(copy->error);
    error_message = copy->error.message;
  } else {
    CopyError error;
    if (!copy->writer->Load(connection_, error)) {
      failed = true;
      error_state = CopyErrorSqlState(error);
      error_message = std::move(error.message);
    }
  }
  if (failed) {
    NoteStatement(duckdb::StatementType::COPY_STATEMENT, StatementText(copy->statement.source),
                  false);
    if (!copy->error_reported) {
      ReportError(error_state, error_message, sink);
    }
  } else {
    NoteStatement(duckdb::StatementType::COPY_STATEMENT, StatementText(copy->statement.source),
                  true);
    AppendCommandComplete(out_, RowCountTag("COPY", copy->writer->Rows()));
  }
  EndCopy(sink, copy->extended, !failed);
}

void Session::FailCopyIn(std::string_view message, MessageSink& sink) {
  const std::unique_ptr<CopyIn> copy = std::move(copy_in_);
  copy_in_ = nullptr;
  if (copy == nullptr) {
    return;
  }
  NoteStatement(duckdb::StatementType::COPY_STATEMENT, StatementText(copy->statement.source),
                false);
  if (!copy->error_reported) {
    ReportError(hyleon::common::kQueryCanceled, "COPY from stdin failed: " + std::string(message),
                sink);
  }
  EndCopy(sink, copy->extended, false);
}

void Session::EndCopyInBatch(MessageSink& sink, bool succeeded) {
  if (!succeeded) {
    pending_statements_.clear();
  }
  while (!pending_statements_.empty()) {
    std::string const sql = std::move(pending_statements_.front());
    pending_statements_.pop_front();
    if (!ExecuteStatementSql(sql, sink)) {
      pending_statements_.clear();
      break;
    }
    if (copy_in_ != nullptr) {
      return;
    }
  }
  AppendReadyForQuery(out_, StatusByte());
  Flush(sink);
}

}
