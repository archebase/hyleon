#include "command_tag.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/buffer.hpp"
#include "pgwire/session.hpp"

#include <cstddef>
#include <duckdb/common/enums/set_scope.hpp>
#include <duckdb/common/enums/set_type.hpp>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/enums/tableref_type.hpp>
#include <duckdb/main/client_config.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/config.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/parser/query_node.hpp>
#include <duckdb/parser/sql_statement.hpp>
#include <functional>
#include <optional>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/server_diagnostics.hpp"
#include "pgwire/types.hpp"
#include "pgwire/values.hpp"
#include "pgwire/whitespace.hpp"
#include "session_internal.hpp"
#include "sql_tokens.hpp"

namespace hyleon::pgwire {

std::string Session::SessionSetting(std::string_view name) const {
  const std::string_view canonical = CanonicalSetting(name);
  if (canonical.empty()) {
    return {};
  }
  const auto entry = settings_.find(canonical);
  return entry == settings_.end() ? std::string() : entry->second;
}

namespace {

std::vector<std::string_view> TokenSpans(std::string_view sql) {
  const SqlTokens tokens = TokenizeSql(sql);
  std::vector<std::string_view> spans;
  for (const auto& token : tokens.items) {
    const std::string_view span = TrimTrailingSemicolonsView(token.text);
    if (!span.empty()) {
      spans.push_back(span);
    }
  }
  return spans;
}

bool IsQuotedSettingValue(std::string_view value) {
  if (value.empty()) {
    return false;
  }
  if (value.front() == '"' || value.front() == '\'') {
    return true;
  }
  return value.size() > 1 && (value.front() == 'E' || value.front() == 'e') && value[1] == '\'';
}

struct RebuiltSetting {
  std::string sql;
  bool rewritten = false;
  bool local_scope = false;
  bool invalid_literal = false;
};

size_t SettingValueStart(const std::vector<std::string_view>& spans, size_t after_name) {
  size_t value_at = after_name + 1;
  if (value_at < spans.size() && (spans[value_at] == "=" || EqualFold(spans[value_at], "TO"))) {
    value_at++;
  }
  return value_at;
}

RebuiltSetting RebuildTimeZone(const std::vector<std::string_view>& spans, size_t at,
                               RebuiltSetting& result) {
  std::string zone;
  for (size_t index = at + 2; index < spans.size(); index++) {
    if (!zone.empty()) {
      zone.push_back(' ');
    }
    zone.append(spans[index]);
  }
  if (zone.empty()) {
    return result;
  }
  if (at + 3 == spans.size() && IsQuotedSettingValue(spans[at + 2])) {
    std::string zone_value;
    if (!UnquoteSettingValue(spans[at + 2], zone_value)) {
      result.invalid_literal = true;
      return result;
    }
    result.sql = "SET TimeZone = " + QuoteSettingValue(zone_value);
  } else {
    result.sql = "SET TimeZone = " + zone;
  }
  result.rewritten = true;
  return result;
}

bool RebuildReadOnlySetting(const std::vector<std::string_view>& spans, size_t at,
                            std::string_view name, RebuiltSetting& result) {
  const size_t value_at = SettingValueStart(spans, at);
  if (value_at >= spans.size()) {
    return false;
  }
  if (!ParseBoolText(spans[value_at]).has_value()) {
    return false;
  }
  result.sql = "SET " + std::string(name) + " = " + QuoteSettingValue(spans[value_at]);
  result.rewritten = true;
  return true;
}

void RebuildListSetting(const std::vector<std::string_view>& spans, size_t at,
                        std::string_view name, RebuiltSetting& result) {
  if (!IsListValuedSetting(name)) {
    return;
  }
  std::vector<std::string> elements;
  bool saw_comma = false;
  for (size_t index = SettingValueStart(spans, at); index < spans.size(); index++) {
    if (spans[index] == ",") {
      saw_comma = true;
      continue;
    }
    std::string element;
    if (!UnquoteSettingValue(spans[index], element)) {
      result.invalid_literal = true;
      return;
    }
    elements.push_back(std::move(element));
  }
  if (!saw_comma) {
    return;
  }
  result.sql = "SET " + std::string(name) + " = " + QuoteSettingValue(EncodeSettingList(elements));
  result.rewritten = true;
}

bool RebuildTimeZoneWords(std::string_view keyword, std::string_view sql, RebuiltSetting& result) {
  if (!EqualFold(keyword, "SHOW") && !EqualFold(keyword, "RESET")) {
    return false;
  }
  const std::vector<std::string_view> spans = TokenSpans(sql);
  if (spans.size() != 3 || !EqualFold(spans[1], "TIME") || !EqualFold(spans[2], "ZONE")) {
    return false;
  }
  result.sql = std::string(EqualFold(keyword, "SHOW") ? "SHOW" : "RESET") + " TimeZone";
  result.rewritten = true;
  return true;
}

bool IsBareAllStatement(std::string_view sql) {
  const std::vector<std::string_view> spans = TokenSpans(sql);
  return spans.size() == 2 && EqualFold(spans[1], "ALL");
}

RebuiltSetting RebuildPostgresSetting(std::string_view sql) {
  RebuiltSetting result;
  result.sql = std::string(sql);
  size_t first = 0;
  const std::string_view keyword = NextWord(sql, first);
  if (RebuildTimeZoneWords(keyword, sql, result)) {
    return result;
  }
  if (!EqualFold(keyword, "SET")) {
    return result;
  }
  const std::vector<std::string_view> spans = TokenSpans(sql);
  if (spans.size() < 3) {
    return result;
  }
  size_t at = 1;
  if (EqualFold(spans[at], "SESSION") || EqualFold(spans[at], "LOCAL")) {
    result.local_scope = EqualFold(spans[at], "LOCAL");
    at++;
  }
  if (at >= spans.size()) {
    return result;
  }
  if (result.local_scope) {
    const bool schema_word = EqualFold(spans[at], "SCHEMA");
    const bool has_assignment =
        at + 1 < spans.size() && (spans[at + 1] == "=" || EqualFold(spans[at + 1], "TO"));
    std::string unscoped = schema_word && !has_assignment ? "SET" : "SET SESSION";
    for (size_t index = at; index < spans.size(); index++) {
      unscoped.push_back(' ');
      unscoped.append(spans[index]);
    }
    result.sql = std::move(unscoped);
    result.rewritten = true;
  }
  if (EqualFold(spans[at], "TIME") && at + 1 < spans.size() && EqualFold(spans[at + 1], "ZONE")) {
    return RebuildTimeZone(spans, at, result);
  }
  const std::string_view name = spans[at];
  if (EqualFold(name, "default_transaction_read_only") &&
      RebuildReadOnlySetting(spans, at, name, result)) {
    return result;
  }
  RebuildListSetting(spans, at, name, result);
  return result;
}

using SettingMap = std::map<std::string, std::string, std::less<>>;

std::string DefaultValueFor(const SettingMap& defaults, std::string_view setting) {
  const auto entry = defaults.find(setting);
  return entry == defaults.end() ? std::string() : entry->second;
}

constexpr int kMinExtraFloatDigits = -15;
constexpr int kMaxExtraFloatDigits = 3;
constexpr int kDefaultExtraFloatDigits = 1;

bool ParseExtraFloatDigits(std::string_view text, int& digits) {
  int32_t parsed = 0;
  if (!ParseDecimalInteger(TrimSpace(text), parsed)) {
    return false;
  }
  if (parsed < kMinExtraFloatDigits || parsed > kMaxExtraFloatDigits) {
    return false;
  }
  digits = parsed;
  return true;
}

constexpr std::string_view kSearchPathSetting = "search_path";

bool IsSearchPathSetting(std::string_view name) {
  return EqualFold(name, kSearchPathSetting) || EqualFold(name, "schema");
}

bool IsSessionScopedEngineSetting(const duckdb::Connection& connection, std::string_view name) {
  if (connection.context == nullptr) {
    return false;
  }
  const auto option = duckdb::DBConfig::GetOptionByName(duckdb::Identifier(std::string(name)));
  if (!option) {
    return false;
  }
  if (option->set_local != nullptr) {
    return option->set_global == nullptr;
  }
  return option->scope == duckdb::SettingScopeTarget::LOCAL_ONLY ||
         option->scope == duckdb::SettingScopeTarget::LOCAL_DEFAULT;
}

bool IsGlobalScopedEngineSetting(const duckdb::Connection& connection, std::string_view name) {
  if (connection.context == nullptr) {
    return false;
  }
  const auto option = duckdb::DBConfig::GetOptionByName(duckdb::Identifier(std::string(name)));
  if (!option) {
    return false;
  }
  if (option->set_global != nullptr) {
    return option->set_local == nullptr;
  }
  return option->scope == duckdb::SettingScopeTarget::GLOBAL_ONLY ||
         option->scope == duckdb::SettingScopeTarget::GLOBAL_DEFAULT;
}

struct SessionLayerSnapshot {
  bool available = false;
  bool is_set = false;
  std::string value;
};

SessionLayerSnapshot CurrentSessionLayerSetting(const duckdb::Connection& connection,
                                                std::string_view name) {
  if (connection.context == nullptr) {
    return {};
  }
  const auto option = duckdb::DBConfig::GetOptionByName(duckdb::Identifier(std::string(name)));
  if (!option || !option->setting_idx.IsValid()) {
    return {};
  }
  const duckdb::idx_t index = option->setting_idx.GetIndex();
  const auto& client = duckdb::ClientConfig::GetConfig(*connection.context);
  SessionLayerSnapshot snapshot;
  snapshot.available = true;
  if (!client.user_settings.IsSet(index)) {
    return snapshot;
  }
  duckdb::Value value;
  if (!client.user_settings.TryGetSetting(
          duckdb::DBConfig::GetConfig(*connection.context->db).user_settings, index, value)) {
    return snapshot;
  }
  snapshot.is_set = true;
  snapshot.value = value.IsNull() ? std::string() : value.ToString();
  return snapshot;
}

void RestoreSessionLayerSetting(duckdb::Connection& connection, std::string_view name,
                                const SessionLayerSnapshot& previous) {
  std::string sql;
  if (previous.available && previous.is_set) {
    sql = "SET SESSION " + duckdb::SQLQuotedIdentifier::ToString(std::string(name)) + " = " +
          duckdb::SQLString::ToString(previous.value);
  } else {
    sql = "RESET SESSION " + duckdb::SQLQuotedIdentifier::ToString(std::string(name));
  }
  auto result = connection.Query(sql);
  if (Failed(result.get())) {
    const FailureReport report = DescribeFailure(result.get(), "the setting could not be restored");
    LogServerDiagnostic("could not restore the session setting ", name, ": ", report.message);
  }
}

std::string CurrentSearchPath(duckdb::Connection& connection) {
  auto result = connection.Query("SELECT current_setting('search_path')");
  if (Failed(result.get()) || result->ColumnCount() == 0 || result->RowCount() == 0) {
    return {};
  }
  return FirstValue(*result).ToString();
}

struct EngineSettingSnapshot {
  bool available = false;
  bool is_null = false;
  std::string value;
};

EngineSettingSnapshot CurrentEngineSetting(duckdb::Connection& connection, std::string_view name) {
  auto known =
      connection.Query("SELECT count(*) FROM duckdb_settings() WHERE lower(name) = lower(" +
                       duckdb::SQLString::ToString(std::string(name)) + ")");
  if (Failed(known.get()) || known->ColumnCount() == 0 || known->RowCount() == 0 ||
      FirstValue(*known).GetValue<int64_t>() == 0) {
    return {};
  }
  auto result = connection.Query("SELECT current_setting(" +
                                 duckdb::SQLString::ToString(std::string(name)) + ")");
  if (Failed(result.get()) || result->ColumnCount() == 0 || result->RowCount() == 0) {
    return {};
  }
  const duckdb::Value value = FirstValue(*result);
  if (value.IsNull()) {
    return {.available = true, .is_null = true, .value = {}};
  }
  return {.available = true, .is_null = false, .value = value.ToString()};
}

void RestoreEngineSetting(duckdb::Connection& connection, std::string_view name,
                          const std::string& value, bool reset) {
  const std::string sql = reset
                              ? "RESET " + duckdb::SQLQuotedIdentifier::ToString(std::string(name))
                              : "SET " + duckdb::SQLQuotedIdentifier::ToString(std::string(name)) +
                                    " = " + duckdb::SQLString::ToString(value);
  auto result = connection.Query(sql);
  if (Failed(result.get())) {
    const FailureReport report = DescribeFailure(result.get(), "the setting could not be restored");
    LogServerDiagnostic("could not restore the session setting ", name, " to ", value, ": ",
                        report.message);
  }
}

std::string ShownSetting(duckdb::SQLStatement& statement) {
  auto& select = statement.Cast<duckdb::SelectStatement>();
  if (!select.node || select.node->type != duckdb::QueryNodeType::SELECT_NODE) {
    return {};
  }
  auto& node = select.node->Cast<duckdb::SelectNode>();
  if (!node.from_table || node.from_table->type != duckdb::TableReferenceType::SHOW_REF) {
    return {};
  }
  return node.from_table->Cast<duckdb::ShowRef>().GetTableName().GetIdentifierName();
}

FieldDescription TextField(std::string name) {
  FieldDescription field;
  field.name = std::move(name);
  field.type_oid = pg_oid::TEXT;
  field.type_size = -1;
  field.type_modifier = -1;
  return field;
}

struct ShownSettingRow {
  std::string name;
  std::string value;
};

void AppendShownSettingRow(Buffer& out, const ShownSettingRow& row,
                           std::vector<std::vector<std::string>>* rows) {
  if (rows != nullptr) {
    rows->push_back({row.value});
    return;
  }
  AppendRowDescription(out, {TextField(row.name)});
  std::string error;
  if (!AppendRowTextFields(out, {row.value}, error)) {
    throw ProtocolError("SHOW " + row.name + ": " + error);
  }
  AppendCommandComplete(out, "SHOW");
}

enum class SetValueStatus : std::uint8_t { kOk, kNotHandled, kFailed };

SetValueStatus EvaluateSetVariableValue(duckdb::Connection& connection,
                                        const duckdb::SetVariableStatement& variable,
                                        std::string& value, FailureReport& failure) {
  if (!variable.value) {
    return SetValueStatus::kOk;
  }
  const auto* constant = dynamic_cast<const duckdb::ConstantExpression*>(variable.value.get());
  if (constant != nullptr) {
    value = constant->GetLiteral().text;
    return SetValueStatus::kOk;
  }
  auto evaluated = connection.Query("SELECT " + variable.value->ToString());
  if (Failed(evaluated.get())) {
    failure = DescribeFailure(evaluated.get());
    return SetValueStatus::kFailed;
  }
  if (evaluated->ColumnCount() == 0) {
    return SetValueStatus::kNotHandled;
  }
  value = FirstValue(*evaluated).ToString();
  return SetValueStatus::kOk;
}

}

Session::SessionStatementAnalysis Session::AnalyzeSessionStatement(std::string_view sql) const {
  SessionStatementAnalysis analysis;
  size_t pos = 0;
  analysis.keyword = NextWord(sql, pos);
  if (!IsSessionStatementKeyword(analysis.keyword)) {
    return analysis;
  }
  size_t after_keyword = pos;
  const std::string_view target = NextWord(sql, after_keyword);
  if (EqualFold(target, "ALL") && IsBareAllStatement(sql)) {
    if (EqualFold(analysis.keyword, "SHOW")) {
      analysis.kind = SessionStatementKind::kAllSettings;
      analysis.fields = {TextField("name"), TextField("setting"), TextField("description")};
      return analysis;
    }
    if (EqualFold(analysis.keyword, "RESET") || EqualFold(analysis.keyword, "DISCARD")) {
      analysis.kind = SessionStatementKind::kAllSettings;
      return analysis;
    }
  }
  const RebuiltSetting rebuilt = RebuildPostgresSetting(sql);
  if (rebuilt.invalid_literal) {
    analysis.kind = SessionStatementKind::kInvalidLiteral;
    return analysis;
  }
  duckdb::Parser parser(*connection_.context);
  try {
    parser.ParseQuery(rebuilt.sql);
  } catch (...) {
    return analysis;
  }
  if (parser.statements.size() != 1 || parser.statements[0] == nullptr) {
    return analysis;
  }
  duckdb::SQLStatement& statement = *parser.statements[0];
  if (statement.type == duckdb::StatementType::SELECT_STATEMENT) {
    const std::string name = ShownSetting(statement);
    const std::string_view canonical = CanonicalSetting(name);
    if (name.empty() || canonical.empty()) {
      return analysis;
    }
    analysis.kind = SessionStatementKind::kShowSetting;
    analysis.fields = {TextField(name)};
    analysis.setting_name = name;
    analysis.canonical = canonical;
    analysis.statement = std::move(parser.statements[0]);
    return analysis;
  }
  if (statement.type != duckdb::StatementType::SET_STATEMENT) {
    return analysis;
  }
  auto& setting = statement.Cast<duckdb::SetStatement>();
  const std::string name = setting.name.GetIdentifierName();
  const SettingDefinition* const definition = FindSetting(name);
  if (definition != nullptr &&
      (definition->read_only || definition->owner == SettingOwner::kDeployment)) {
    analysis.kind = SessionStatementKind::kRefusedSetting;
    analysis.setting_name = name;
    analysis.statement = std::move(parser.statements[0]);
    return analysis;
  }
  if (setting.scope == duckdb::SetScope::GLOBAL || setting.scope == duckdb::SetScope::VARIABLE) {
    return analysis;
  }
  const std::string_view canonical = CanonicalSetting(name);
  const bool global_session_setting =
      setting.scope == duckdb::SetScope::SESSION && IsGlobalScopedEngineSetting(connection_, name);
  const bool global_reset_setting = setting.set_type == duckdb::SetType::RESET &&
                                    setting.scope != duckdb::SetScope::SESSION &&
                                    IsGlobalScopedEngineSetting(connection_, name);
  if (canonical.empty() && !rebuilt.rewritten && !IsSearchPathSetting(name) &&
      !IsSessionScopedEngineSetting(connection_, name) && !global_session_setting &&
      !global_reset_setting) {
    return analysis;
  }
  analysis.kind = SessionStatementKind::kSetSetting;
  analysis.normalized = rebuilt.sql;
  analysis.rewritten = rebuilt.rewritten;
  analysis.local_scope = rebuilt.local_scope;
  analysis.setting_name = name;
  analysis.canonical = canonical;
  analysis.statement = std::move(parser.statements[0]);
  return analysis;
}

Session::SessionOptionPlan Session::PlanSessionOption(std::string_view sql) const {
  SessionOptionPlan plan;
  const SessionStatementAnalysis analysis = AnalyzeSessionStatement(sql);
  if (analysis.kind == SessionStatementKind::kNotHandled) {
    return plan;
  }
  plan.handled = true;
  plan.returns_rows = !analysis.fields.empty();
  plan.fields = analysis.fields;
  return plan;
}

Session::SessionStatementOutcome Session::ApplyAllSessionSettings(
    std::string_view keyword, MessageSink& sink, std::vector<std::vector<std::string>>* rows) {
  const auto remember_session_settings = [this]() {
    for (const auto& definition : MutableSessionSettings()) {
      RememberTransactionSetting(definition.name, SessionSetting(definition.name),
                                 DefaultValueFor(defaults_, definition.name));
    }
  };
  const auto restored_to_defaults = [this]() {
    return std::ranges::all_of(
        MutableSessionSettings(), [this](const SettingDefinition& definition) {
          return SessionSetting(definition.name) == DefaultValueFor(defaults_, definition.name);
        });
  };
  if (EqualFold(keyword, "SHOW")) {
    ShowAllSettings(rows);
    return SessionStatementOutcome::kHandled;
  }
  if (EqualFold(keyword, "RESET")) {
    if (state_ == TransactionState::InTransaction) {
      remember_session_settings();
    }
    RestoreDefaultSettings(sink);
    if (!restored_to_defaults()) {
      return SessionStatementOutcome::kFailed;
    }
    AppendCommandComplete(out_, SettingTag("RESET"));
    return SessionStatementOutcome::kHandled;
  }
  if (EqualFold(keyword, "DISCARD")) {
    if (state_ != TransactionState::Idle) {
      ReportError(sqlstate::ACTIVE_SQL_TRANSACTION,
                  "DISCARD ALL cannot run inside a transaction block", sink);
      return SessionStatementOutcome::kFailed;
    }
    DiscardSessionState();
    transaction_settings_.clear();
    RestoreDefaultSettings(sink);
    if (!restored_to_defaults()) {
      return SessionStatementOutcome::kFailed;
    }
    AppendCommandComplete(out_, "DISCARD ALL");
    return SessionStatementOutcome::kHandled;
  }
  return SessionStatementOutcome::kNotHandled;
}

Session::SessionStatementOutcome Session::TrySessionOption(
    std::string_view sql, MessageSink& sink, std::vector<std::vector<std::string>>* rows) {
  const SessionStatementAnalysis analysis = AnalyzeSessionStatement(sql);
  switch (analysis.kind) {
    case SessionStatementKind::kNotHandled:
      return SessionStatementOutcome::kNotHandled;
    case SessionStatementKind::kInvalidLiteral:
      ReportError(sqlstate::INVALID_PARAMETER_VALUE, "invalid escape sequence in a setting value",
                  sink);
      return SessionStatementOutcome::kFailed;
    case SessionStatementKind::kAllSettings:
      return ApplyAllSessionSettings(analysis.keyword, sink, rows);
    default:
      break;
  }
  return ApplyParsedSessionStatement(analysis, sink, rows);
}

Session::SessionStatementOutcome Session::ApplyParsedSessionStatement(
    const SessionStatementAnalysis& analysis, MessageSink& sink,
    std::vector<std::vector<std::string>>* rows) {
  if (analysis.kind == SessionStatementKind::kShowSetting) {
    AppendShownSettingRow(out_, {analysis.setting_name, SessionSetting(analysis.canonical)}, rows);
    return SessionStatementOutcome::kHandled;
  }
  if (analysis.kind == SessionStatementKind::kRefusedSetting) {
    ReportError(sqlstate::CANNOT_CHANGE_RUNTIME_PARAM,
                "parameter \"" + analysis.setting_name + "\" cannot be changed", sink);
    return SessionStatementOutcome::kFailed;
  }
  auto& setting = analysis.statement->Cast<duckdb::SetStatement>();
  const std::string_view canonical = analysis.canonical;
  if (analysis.local_scope && state_ != TransactionState::InTransaction) {
    AppendNoticeResponse(
        out_, {"WARNING", sqlstate::WARNING, "SET LOCAL can only be used in transaction blocks"});
    AppendCommandComplete(out_, SettingTag("SET"));
    return SessionStatementOutcome::kHandled;
  }
  if (canonical.empty()) {
    const std::string name(setting.name.GetIdentifierName());
    const bool is_search_path = IsSearchPathSetting(name);
    const bool track = state_ == TransactionState::InTransaction;
    const bool global_reset = !is_search_path && IsGlobalScopedEngineSetting(connection_, name) &&
                              setting.set_type == duckdb::SetType::RESET &&
                              setting.scope != duckdb::SetScope::SESSION && !analysis.local_scope;
    const bool session_layer_override =
        track && !is_search_path && IsGlobalScopedEngineSetting(connection_, name) &&
        (analysis.local_scope || setting.set_type == duckdb::SetType::RESET ||
         setting.scope == duckdb::SetScope::SESSION);
    const std::string search_path_before =
        track && is_search_path ? CurrentSearchPath(connection_) : std::string();
    const EngineSettingSnapshot engine_before = track && !is_search_path && !session_layer_override
                                                    ? CurrentEngineSetting(connection_, name)
                                                    : EngineSettingSnapshot{};
    const SessionLayerSnapshot session_layer_before =
        session_layer_override || global_reset ? CurrentSessionLayerSetting(connection_, name)
                                               : SessionLayerSnapshot{};
    auto result = connection_.Query(analysis.normalized);
    if (Failed(result.get())) {
      ReportError(DescribeFailure(result.get()), sink);
      return SessionStatementOutcome::kFailed;
    }
    if (global_reset && session_layer_before.is_set) {
      RestoreSessionLayerSetting(connection_, name, SessionLayerSnapshot{});
    }
    if (track && is_search_path) {
      if (analysis.local_scope) {
        RememberTransactionSetting(kSearchPathSetting, search_path_before, std::nullopt);
      } else {
        RememberTransactionSetting(kSearchPathSetting, search_path_before,
                                   CurrentSearchPath(connection_));
      }
    } else if (session_layer_override) {
      RememberSessionLayerTransactionSetting(name, session_layer_before.is_set,
                                             session_layer_before.value, analysis.local_scope);
    } else if (track && engine_before.available) {
      const EngineSettingSnapshot engine_after =
          analysis.local_scope ? EngineSettingSnapshot{} : CurrentEngineSetting(connection_, name);
      RememberEngineTransactionSetting(name, engine_before.value, engine_before.is_null,
                                       analysis.local_scope, engine_after.value,
                                       engine_after.available);
    }
    AppendCommandComplete(out_, SettingTag(EqualFold(analysis.keyword, "SET") ? "SET" : "RESET"));
    return SessionStatementOutcome::kHandled;
  }
  if (setting.set_type == duckdb::SetType::RESET) {
    const std::string previous = SessionSetting(canonical);
    RestoreDefaultSetting(canonical, sink);
    if (SessionSetting(canonical) != DefaultValueFor(defaults_, canonical)) {
      return SessionStatementOutcome::kFailed;
    }
    if (analysis.local_scope) {
      RememberTransactionSetting(canonical, previous, std::nullopt);
    } else {
      RememberTransactionSetting(canonical, previous, SessionSetting(canonical));
    }
    AppendCommandComplete(out_, SettingTag(EqualFold(analysis.keyword, "SET") ? "SET" : "RESET"));
    return SessionStatementOutcome::kHandled;
  }
  std::string value;
  const auto& variable = setting.Cast<duckdb::SetVariableStatement>();
  FailureReport value_failure;
  const SetValueStatus value_status =
      EvaluateSetVariableValue(connection_, variable, value, value_failure);
  if (value_status == SetValueStatus::kFailed) {
    ReportError(value_failure, sink);
    return SessionStatementOutcome::kFailed;
  }
  if (value_status == SetValueStatus::kNotHandled) {
    return SessionStatementOutcome::kNotHandled;
  }
  const std::string previous = SessionSetting(canonical);
  if (!ApplySessionSetting(canonical, value, sink)) {
    return SessionStatementOutcome::kFailed;
  }
  if (analysis.local_scope) {
    RememberTransactionSetting(canonical, previous, std::nullopt);
  } else {
    RememberTransactionSetting(canonical, previous, SessionSetting(canonical));
  }
  AppendCommandComplete(out_, SettingTag("SET"));
  if (IsReportedSetting(canonical)) {
    const std::string stored = SessionSetting(canonical);
    AppendParameterStatus(out_, {canonical, stored});
  }
  return SessionStatementOutcome::kHandled;
}

bool Session::ApplySessionSetting(std::string_view setting, const std::string& value,
                                  MessageSink& sink) {
  const SettingDefinition* const definition = FindSetting(setting);
  const SettingValidation validation =
      definition == nullptr ? SettingValidation::kNone : definition->validation;
  const std::string key(setting);
  switch (validation) {
    case SettingValidation::kTimeZone: {
      auto result = connection_.Query(SetTimeZoneSql(value));
      if (Failed(result.get())) {
        const FailureReport report = DescribeFailure(result.get(), "the TimeZone could not be set");
        auto current = connection_.Query("SELECT current_setting('TimeZone')");
        if (Failed(current.get()) || current->ColumnCount() == 0) {
          ReportError(report, sink);
          return false;
        }
        const std::string in_effect = FirstValue(*current).ToString();
        if (!EqualFold(in_effect, value)) {
          ReportError(sqlstate::INVALID_PARAMETER_VALUE,
                      R"(invalid value for parameter "TimeZone": ")" + value + "\"", sink);
          return false;
        }
      }
      settings_[key] = value;
      return true;
    }
    case SettingValidation::kBoolean: {
      const std::optional<bool> parsed = ParseBoolTextOption(value);
      if (!parsed.has_value()) {
        ReportError(
            sqlstate::INVALID_PARAMETER_VALUE,
            R"(invalid value for parameter "default_transaction_read_only": ")" + value + "\"",
            sink);
        return false;
      }
      settings_[key] = *parsed ? "on" : "off";
      return true;
    }
    case SettingValidation::kClientEncoding:
      if (!EqualFold(value, "UTF8") && !EqualFold(value, "UNICODE")) {
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED,
                    "only the UTF8 client encoding is supported by this server", sink);
        return false;
      }
      settings_[key] = "UTF8";
      return true;
    case SettingValidation::kDateStyle:
      if (!EqualFold(value, "ISO") && !EqualFold(value, "ISO, MDY")) {
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED,
                    "only the ISO date style is supported by this server", sink);
        return false;
      }
      settings_[key] = value;
      return true;
    case SettingValidation::kIntervalStyle:
      if (!EqualFold(value, "postgres")) {
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED,
                    "only the postgres interval style is supported by this server", sink);
        return false;
      }
      settings_[key] = value;
      return true;
    case SettingValidation::kExtraFloatDigits: {
      int digits = 0;
      if (!ParseExtraFloatDigits(value, digits)) {
        ReportError(sqlstate::INVALID_PARAMETER_VALUE,
                    R"(invalid value for parameter "extra_float_digits": ")" + value + "\"", sink);
        return false;
      }
      settings_[key] = std::to_string(digits);
      return true;
    }
    case SettingValidation::kStandardConformingStrings: {
      const std::optional<bool> parsed = ParseBoolTextOption(value);
      if (parsed.has_value() && *parsed) {
        settings_[key] = "on";
        return true;
      }
      if (parsed.has_value()) {
        ReportError(sqlstate::FEATURE_NOT_SUPPORTED,
                    "only standard_conforming_strings=on is supported by this server", sink);
        return false;
      }
      ReportError(sqlstate::INVALID_PARAMETER_VALUE,
                  R"(invalid value for parameter "standard_conforming_strings": ")" + value + "\"",
                  sink);
      return false;
    }
    case SettingValidation::kNone:
      break;
  }
  settings_[key] = value;
  return true;
}

void Session::RememberTransactionSetting(std::string_view setting, std::string previous,
                                         std::optional<std::string> session_value) {
  if (state_ != TransactionState::InTransaction) {
    return;
  }
  const auto inserted = transaction_settings_.try_emplace(std::string(setting));
  TransactionSettingUndo& undo = inserted.first->second;
  if (inserted.second) {
    undo.previous = std::move(previous);
  }
  if (!session_value.has_value()) {
    undo.local = true;
    return;
  }
  undo.session_value = std::move(*session_value);
  undo.has_session_value = true;
}

void Session::RememberEngineTransactionSetting(std::string_view setting, std::string previous,
                                               bool previous_is_null, bool local,
                                               const std::string& session_value,
                                               bool has_session_value) {
  if (state_ != TransactionState::InTransaction) {
    return;
  }
  const auto inserted = transaction_settings_.try_emplace(std::string(setting));
  TransactionSettingUndo& undo = inserted.first->second;
  if (inserted.second) {
    undo.previous = std::move(previous);
    undo.previous_is_null = previous_is_null;
    undo.engine_owned = true;
  }
  if (has_session_value) {
    undo.session_value = session_value;
    undo.has_session_value = true;
  }
  if (local) {
    undo.local = true;
  }
}

void Session::RememberSessionLayerTransactionSetting(std::string_view setting,
                                                     bool had_session_value,
                                                     std::string session_value, bool local) {
  if (state_ != TransactionState::InTransaction) {
    return;
  }
  const auto inserted = transaction_settings_.try_emplace(std::string(setting));
  TransactionSettingUndo& undo = inserted.first->second;
  if (inserted.second) {
    undo.engine_owned = true;
    undo.session_layer = true;
    undo.had_session_layer_value = had_session_value;
    undo.session_layer_value = std::move(session_value);
  }
  if (local) {
    undo.local = true;
  }
}

void Session::RestoreTransactionSettings(bool rollback) {
  TransactionSettingUndoMap saved;
  saved.swap(transaction_settings_);
  for (const auto& entry : saved) {
    const TransactionSettingUndo& undo = entry.second;
    if (undo.session_layer) {
      if (rollback || undo.local) {
        SessionLayerSnapshot previous;
        previous.available = true;
        previous.is_set = undo.had_session_layer_value;
        previous.value = undo.session_layer_value;
        RestoreSessionLayerSetting(connection_, entry.first, previous);
      }
      continue;
    }
    if (rollback) {
      ApplyRestoredTransactionSetting(entry.first, undo.previous, undo.previous_is_null,
                                      undo.engine_owned);
      continue;
    }
    if (undo.local) {
      ApplyRestoredTransactionSetting(
          entry.first, undo.has_session_value ? undo.session_value : undo.previous,
          undo.has_session_value ? false : undo.previous_is_null, undo.engine_owned);
    }
  }
}

void Session::ApplyRestoredTransactionSetting(std::string_view setting, const std::string& value,
                                              bool previous_is_null, bool engine_owned) {
  const std::string key(setting);
  if (IsSearchPathSetting(setting)) {
    auto result = connection_.Query("SET " + std::string(kSearchPathSetting) + " = " +
                                    duckdb::SQLString::ToString(value));
    if (Failed(result.get())) {
      const FailureReport report =
          DescribeFailure(result.get(), "the setting could not be restored");
      LogServerDiagnostic("could not restore the session setting ", key, " to ", value, ": ",
                          report.message);
    }
    return;
  }
  if (engine_owned) {
    RestoreEngineSetting(connection_, setting, value, previous_is_null);
    return;
  }
  const auto entry = settings_.find(key);
  if (entry != settings_.end() && entry->second == value) {
    return;
  }
  if (EqualFold(setting, "TimeZone")) {
    auto result = connection_.Query(SetTimeZoneSql(value));
    if (Failed(result.get())) {
      const FailureReport report =
          DescribeFailure(result.get(), "the setting could not be restored");
      LogServerDiagnostic("could not restore the session setting ", key, " to ", value, ": ",
                          report.message);
      return;
    }
  }
  settings_[key] = value;
  if (IsReportedSetting(setting)) {
    AppendParameterStatus(out_, {setting, value});
  }
}

void Session::RestoreDefaultSetting(std::string_view setting, MessageSink& sink) {
  const std::string key(setting);
  const std::string value = DefaultValueFor(defaults_, setting);
  if (settings_[key] == value) {
    return;
  }
  if (EqualFold(setting, "TimeZone")) {
    auto result = connection_.Query(SetTimeZoneSql(value));
    if (Failed(result.get())) {
      ReportError(DescribeFailure(result.get(), "the setting could not be restored"), sink);
      return;
    }
  }
  settings_[key] = value;
  if (IsReportedSetting(setting)) {
    AppendParameterStatus(out_, {CanonicalSetting(setting), value});
  }
}

void Session::RestoreDefaultSettings(MessageSink& sink) {
  for (const auto& definition : MutableSessionSettings()) {
    RestoreDefaultSetting(definition.name, sink);
  }
}

void Session::ShowAllSettings(std::vector<std::vector<std::string>>* rows) {
  std::map<std::string, std::string, std::less<>> shown;
  for (const auto& definition : SessionSettings()) {
    const auto entry = settings_.find(definition.name);
    shown[std::string(definition.name)] = entry == settings_.end() ? std::string() : entry->second;
  }
  if (rows != nullptr) {
    for (const auto& entry : shown) {
      rows->push_back({entry.first, entry.second, std::string()});
    }
    return;
  }
  AppendRowDescription(out_, {TextField("name"), TextField("setting"), TextField("description")});
  for (const auto& entry : shown) {
    std::string error;
    if (!AppendRowTextFields(out_, {entry.first, entry.second, std::string_view()}, error)) {
      throw ProtocolError("SHOW " + entry.first + ": " + error);
    }
  }
  AppendCommandComplete(out_, "SHOW");
}

uint32_t Session::ServerVersionNum() const {
  const auto entry = settings_.find("server_version");
  if (entry == settings_.end()) {
    return 0;
  }
  const uint32_t version_num = ParseServerVersionNum(entry->second);
  return ServerVersionNumOf(version_num / 10000, version_num % 10000);
}

int Session::ExtraFloatDigits() const {
  const auto entry = settings_.find("extra_float_digits");
  if (entry == settings_.end()) {
    return kDefaultExtraFloatDigits;
  }
  int digits = kDefaultExtraFloatDigits;
  if (!ParseExtraFloatDigits(entry->second, digits)) {
    return kDefaultExtraFloatDigits;
  }
  return digits;
}

}
