#include <duckdb.h>
#include "hyleon/pgwire/session.hpp"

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
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../detail/command_tag.hpp"
#include "../detail/session_checkpoint.hpp"
#include "../detail/session_helpers.hpp"
#include "../detail/session_scan.hpp"
#include "../detail/session_settings.hpp"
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
#include "duckdb/parser/statement/multi_statement.hpp"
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
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
#include "hyleon/pgwire/statement_text.hpp"
#include "hyleon/pgwire/types.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {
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
      (void)DecodeSqlLiteral(sql.substr(pos, quoted.end - pos), SqlLiteralKind::Identifier, part);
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
    if (lexeme.kind == SqlLexemeKind::End) {
      return false;
    }
    if (lexeme.kind != SqlLexemeKind::Word || !EqualFold(lexeme.text, "IF")) {
      continue;
    }
    size_t probe = pos;
    const SqlLexeme not_lexeme = NextLexeme(sql, probe);
    if (not_lexeme.kind != SqlLexemeKind::Word || !EqualFold(not_lexeme.text, "NOT")) {
      continue;
    }
    const SqlLexeme exists = NextLexeme(sql, probe);
    if (exists.kind != SqlLexemeKind::Word || !EqualFold(exists.text, "EXISTS")) {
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

enum class SkippedDdlKind : unsigned char { FromQuery, Columns, Drop };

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
    return text.CreateFillsFromQuery() ? SkippedDdlKind::FromQuery : SkippedDdlKind::Columns;
  }
  return SkippedDdlKind::Drop;
}

std::string SkippedDdlTag(SkippedDdlKind kind, const StatementText& text) {
  if (kind == SkippedDdlKind::FromQuery) {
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
  const bool create = *kind != SkippedDdlKind::Drop;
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
    AppendNoticeResponse(out_, {kSeverityNotice, hyleon::common::kDuplicateTable,
                                "relation \"" + leaf + "\" already exists, skipping"});
  } else {
    if (existing) {
      return false;
    }
    AppendNoticeResponse(out_, {kSeverityNotice, hyleon::common::kUndefinedTable,
                                "table \"" + leaf + "\" does not exist, skipping"});
  }
  AppendCommandComplete(out_, SkippedDdlTag(*kind, text));
  NoteStatement(
      create ? duckdb::StatementType::CREATE_STATEMENT : duckdb::StatementType::DROP_STATEMENT,
      text, true);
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
    ReportError(hyleon::common::kFeatureNotSupported, scope_error, sink);
    return false;
  }
  return true;
}

namespace {

bool SqlContainsCaseInsensitive(std::string_view sql, std::string_view keyword) {
  if (sql.size() < keyword.size()) {
    return false;
  }
  for (size_t i = 0; i + keyword.size() <= sql.size(); i++) {
    size_t matched = 0;
    while (matched < keyword.size()) {
      char c = sql[i + matched];
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c + ('a' - 'A'));
      }
      if (c != keyword[matched]) {
        break;
      }
      matched++;
    }
    if (matched == keyword.size()) {
      return true;
    }
  }
  return false;
}

bool SqlMayContainPragma(std::string_view sql) {
  return SqlContainsCaseInsensitive(sql, "pragma") || SqlContainsCaseInsensitive(sql, "import") ||
         SqlContainsCaseInsensitive(sql, "copy") || SqlContainsCaseInsensitive(sql, "checkpoint");
}

bool StatementUsesDisallowedPragma(const duckdb::SQLStatement& statement, std::string& denied) {
  switch (statement.type) {
    case duckdb::StatementType::PRAGMA_STATEMENT: {
      const auto& pragma = statement.Cast<duckdb::PragmaStatement>();
      if (pragma.info != nullptr) {
        const std::string name = pragma.info->name.GetIdentifierName();
        if (!hyleon::auth::IsAllowedPragmaName(name)) {
          denied = name;
          return true;
        }
      }
      return false;
    }
    case duckdb::StatementType::MULTI_STATEMENT: {
      const auto& multi = statement.Cast<duckdb::MultiStatement>();
      for (const auto& child : multi.statements) {
        if (child != nullptr && StatementUsesDisallowedPragma(*child, denied)) {
          return true;
        }
      }
      return false;
    }
    case duckdb::StatementType::EXPLAIN_STATEMENT: {
      const auto& explain = statement.Cast<duckdb::ExplainStatement>();
      return explain.stmt != nullptr && StatementUsesDisallowedPragma(*explain.stmt, denied);
    }
    case duckdb::StatementType::PREPARE_STATEMENT: {
      const auto& prepare = statement.Cast<duckdb::PrepareStatement>();
      return prepare.statement != nullptr &&
             StatementUsesDisallowedPragma(*prepare.statement, denied);
    }
    default:
      return false;
  }
}

std::optional<std::string> DisallowedPragmaInSql(duckdb::ClientContext& context,
                                                 std::string_view sql) {
  if (!SqlMayContainPragma(sql)) {
    return std::nullopt;
  }
  try {
    duckdb::Parser parser(context);
    parser.ParseQuery(std::string(sql));
    for (const auto& statement : parser.statements) {
      std::string denied;
      if (statement != nullptr && StatementUsesDisallowedPragma(*statement, denied)) {
        return denied;
      }
    }
  } catch (...) {
    return std::nullopt;
  }
  return std::nullopt;
}

}

bool Session::PrepareStatement(const StatementText& text, Statement& statement, MessageSink& sink) {
  statement.truncate_statement =
      ::hyleon::pgwire::ResolveTruncateStatement(*connection_.context, text.Text());
  std::vector<TempTableAtCommit> tables_at_commit;
  std::vector<DomainChange> domain_changes;
  std::string rewrite_error;
  std::optional<FailureReport> table_columns_failure;
  SqlRewriteError rewrite_failure;
  RewriteScope scope{options_.catalog, &settings_, &tables_at_commit};
  scope.error = &rewrite_error;
  scope.setting_value = [this](std::string_view name) -> std::optional<std::string> {
    if (CanonicalSetting(name).empty()) {
      return std::nullopt;
    }
    return DisplayedSessionSetting(name);
  };
  scope.table_columns = [this, &table_columns_failure](const std::string& target) {
    std::vector<std::string> columns;
    table_columns_failure = TableColumns(connection_, target, columns);
    return columns;
  };
  scope.set_config = [this](std::string_view name, std::string_view value, bool is_local,
                            std::string& result) -> std::optional<SqlRewriteFailure> {
    std::string failure_sqlstate;
    std::string failure_message;
    if (!TrySetConfig(name, value, is_local, result, failure_sqlstate, failure_message)) {
      return SqlRewriteFailure{failure_message, failure_sqlstate};
    }
    return std::nullopt;
  };
  scope.domains = &domains_;
  scope.domain_changes = &domain_changes;
  const std::string rewritten(
      RewritePostgresSql(text.Text(), statement.copy_syntax, scope, &rewrite_failure));
  if (rewrite_failure.has_value()) {
    return RejectRewrite(*rewrite_failure, sink);
  }
  if (const auto denied = DisallowedPragmaInSql(*connection_.context, rewritten);
      denied.has_value()) {
    bool superuser = false;
    try {
      superuser = CopyFileAccessAllowed(*connection_.context);
    } catch (...) {
      superuser = options_.superuser;
    }
    if (!superuser) {
      ReportError(
          hyleon::common::kInsufficientPrivilege,
          "Permission Error: permission denied: PRAGMA \"" + *denied + "\" requires a superuser",
          sink);
      return false;
    }
  }
  if (!RejectRewriteFailure(table_columns_failure, rewrite_error, sink)) {
    return false;
  }
  {
    ::hyleon::pgwire::TruncateStatementScope const scope(*connection_.context,
                                                         statement.truncate_statement);
    statement.handle = connection_.Prepare(rewritten);
  }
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
    ReportError(hyleon::common::kFeatureNotSupported, CheckpointRefusalMessage(), sink);
    return false;
  }
  statement.sql = rewritten;
  statement.text = text;
  statement.tables_at_commit = std::move(tables_at_commit);
  statement.domain_changes = std::move(domain_changes);

  for (const auto& notice : UniqueConstraintNotices(*statement.handle)) {
    AppendNoticeResponse(out_, {kSeverityNotice, hyleon::common::kWarning, notice});
  }

  const duckdb::idx_t param_count = statement.handle->GetParameterCount();
  if (!FitsWireCount(param_count)) {
    statement.handle = nullptr;
    ReportError(hyleon::common::kProgramLimitExceeded,
                WireCountExceeded("statement parameters", param_count), sink);
    return false;
  }
  statement.param_oids.assign(param_count, pg_oid::kText);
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
    ReportError(hyleon::common::kProgramLimitExceeded,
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
    if (param.format == kFormatText) {
      values.push_back(param.is_null ? duckdb::Value() : duckdb::Value(param.data));
      continue;
    }
    if (param.format != kFormatBinary) {
      ReportError(hyleon::common::kInvalidParameterValue, UnsupportedFormatCode(param.format),
                  sink);
      return false;
    }
    const uint32_t type_oid =
        i < statement.param_oids.size() ? statement.param_oids[i] : pg_oid::kText;
    if (!SupportsBinaryType(type_oid)) {
      ReportError(hyleon::common::kUndefinedFunction,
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
      ReportError(hyleon::common::kDatetimeFieldOverflow,
                  "the time value of bind parameter " + std::to_string(i + 1) +
                      " is outside the range this server can represent",
                  sink);
      return false;
    }
    const bool truncated = status == BinaryValueStatus::Truncated;
    ReportError(truncated ? std::string(hyleon::common::kProtocolViolation)
                          : std::string(hyleon::common::kInvalidBinaryRepresentation),
                truncated
                    ? std::string("insufficient data left in message")
                    : "incorrect binary data format in bind parameter " + std::to_string(i + 1),
                sink);
    return false;
  }
  return true;
}

bool Session::CheckBinaryResults(const Statement& statement,
                                 const std::vector<ColumnDescription>& columns,
                                 const std::vector<int16_t>& result_formats, MessageSink& sink) {
  if (result_formats.size() > 1 && result_formats.size() != columns.size()) {
    ReportError(hyleon::common::kProtocolViolation,
                ResultFormatCountMessage(result_formats.size(), columns.size()), sink);
    return false;
  }
  for (size_t i = 0; statement.returns_rows && i < columns.size(); i++) {
    const int16_t format = ResultFormatAt(result_formats, i);
    if (format == kFormatText) {
      continue;
    }
    if (!IsFormatCode(format)) {
      ReportError(hyleon::common::kInvalidParameterValue, UnsupportedFormatCode(format), sink);
      return false;
    }
    if (!SupportsBinaryLogicalType(columns[i].type)) {
      ReportError(hyleon::common::kUndefinedFunction,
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
    if (ResultFormatAt(result_formats, column) == kFormatBinary) {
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
    return SkippedCreation::Failed;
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
    return SkippedCreation::NotSkipped;
  }
  const std::string name = CreatedObjectLeafName(statement.sql);
  AppendNoticeResponse(out_, {kSeverityNotice, hyleon::common::kDuplicateTable,
                              name.empty() ? std::string("relation already exists, skipping")
                                           : "relation \"" + name + "\" already exists, skipping"});
  if (EqualFold(StatementWord(statement.sql, 0), "SELECT")) {
    AppendRowDescription(out_, FieldsWithResultFormats(statement.fields, {}));
  }
  AppendCommandComplete(out_, tag);
  return SkippedCreation::Skipped;
}

bool Session::RunStatement(Statement& statement, duckdb::vector<duckdb::Value>& values,
                           const std::vector<int16_t>& result_formats, MessageSink& sink) {
  ::hyleon::pgwire::TruncateStatementScope const scope(*connection_.context,
                                                       statement.truncate_statement);
  const duckdb::StatementType statement_type = statement.handle->GetStatementType();
  if (RefuseWriteInReadOnlyTransaction(statement_type, statement.writes, statement.sql, sink)) {
    NoteStatement(statement_type, statement.text, false);
    return false;
  }
  if (!statement.returns_rows) {
    const SkippedCreation skipped = RunNonRowStatement(statement, values, sink);
    if (skipped == SkippedCreation::Failed) {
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
        ReportError(hyleon::common::kFeatureNotSupported, row_error, sink);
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

}
