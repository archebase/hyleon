#include "detail/command_tag.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/pg_settings_catalog.hpp"
#include "hyleon/pgwire/session.hpp"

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
#include <optional>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/session_helpers.hpp"
#include "detail/session_scan.hpp"
#include "detail/session_settings.hpp"
#include "detail/session_settings_internal.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {
namespace {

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

enum class SetValueStatus : std::uint8_t { Ok, NotHandled, Failed };

SetValueStatus EvaluateSetVariableValue(duckdb::Connection& connection,
                                        const duckdb::SetVariableStatement& variable,
                                        std::string& value, FailureReport& failure) {
  if (!variable.value) {
    return SetValueStatus::Ok;
  }
  const auto* constant = dynamic_cast<const duckdb::ConstantExpression*>(variable.value.get());
  if (constant != nullptr) {
    value = constant->GetLiteral().text;
    return SetValueStatus::Ok;
  }
  auto evaluated = connection.Query("SELECT " + variable.value->ToString());
  if (Failed(evaluated.get())) {
    failure = DescribeFailure(evaluated.get());
    return SetValueStatus::Failed;
  }
  if (evaluated->ColumnCount() == 0) {
    return SetValueStatus::NotHandled;
  }
  value = FirstValue(*evaluated).ToString();
  return SetValueStatus::Ok;
}

}  // namespace

}  // namespace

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
      analysis.kind = SessionStatementKind::AllSettings;
      analysis.fields = {TextField("name"), TextField("setting"), TextField("description")};
      return analysis;
    }
    if (EqualFold(analysis.keyword, "RESET") || EqualFold(analysis.keyword, "DISCARD")) {
      analysis.kind = SessionStatementKind::AllSettings;
      return analysis;
    }
  }
  const RebuiltSetting rebuilt = RebuildPostgresSetting(sql);
  if (rebuilt.invalid_literal) {
    analysis.kind = SessionStatementKind::InvalidLiteral;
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
    if (name.empty()) {
      return analysis;
    }
    if (canonical.empty()) {
      const bool known_metadata = FindPgSettingMetadata(name) != nullptr;
      const bool known_definition = FindSetting(name) != nullptr;
      const bool extension_show = EqualFold(name, "tables") || EqualFold(name, "databases") ||
                                  EqualFold(name, "catalogs") || EqualFold(name, "schemas") ||
                                  EqualFold(name, "indexes") || EqualFold(name, "create");
      if (!known_metadata && !known_definition && !extension_show) {
        analysis.kind = SessionStatementKind::UnknownSetting;
        analysis.setting_name = name;
        return analysis;
      }
      return analysis;
    }
    analysis.kind = SessionStatementKind::ShowSetting;
    analysis.fields = {TextField(std::string(canonical))};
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
  if (definition != nullptr) {
    std::string sqlstate_text;
    std::string message;
    if (!ContextAllowsSetting(*definition, SessionIsSuperuser(), sqlstate_text, message)) {
      analysis.kind = SessionStatementKind::RefusedSetting;
      analysis.setting_name = name;
      analysis.statement = std::move(parser.statements[0]);
      return analysis;
    }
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
  analysis.kind = SessionStatementKind::SetSetting;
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
  if (analysis.kind == SessionStatementKind::NotHandled) {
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
    return SessionStatementOutcome::Handled;
  }
  if (EqualFold(keyword, "RESET")) {
    if (state_ == TransactionState::InTransaction) {
      remember_session_settings();
    }
    RestoreDefaultSettings(sink);
    if (!restored_to_defaults()) {
      return SessionStatementOutcome::Failed;
    }
    AppendCommandComplete(out_, SettingTag("RESET"));
    return SessionStatementOutcome::Handled;
  }
  if (EqualFold(keyword, "DISCARD")) {
    if (state_ != TransactionState::Idle) {
      ReportError(hyleon::common::kActiveSqlTransaction,
                  "DISCARD ALL cannot run inside a transaction block", sink);
      return SessionStatementOutcome::Failed;
    }
    DiscardSessionState();
    transaction_settings_.clear();
    RestoreDefaultSettings(sink);
    if (!restored_to_defaults()) {
      return SessionStatementOutcome::Failed;
    }
    AppendCommandComplete(out_, "DISCARD ALL");
    return SessionStatementOutcome::Handled;
  }
  return SessionStatementOutcome::NotHandled;
}

Session::SessionStatementOutcome Session::TrySessionOption(
    std::string_view sql, MessageSink& sink, std::vector<std::vector<std::string>>* rows) {
  const SessionStatementAnalysis analysis = AnalyzeSessionStatement(sql);
  switch (analysis.kind) {
    case SessionStatementKind::NotHandled:
      return SessionStatementOutcome::NotHandled;
    case SessionStatementKind::InvalidLiteral:
      ReportError(hyleon::common::kInvalidParameterValue,
                  "invalid escape sequence in a setting value", sink);
      return SessionStatementOutcome::Failed;
    case SessionStatementKind::AllSettings:
      return ApplyAllSessionSettings(analysis.keyword, sink, rows);
    default:
      break;
  }
  return ApplyParsedSessionStatement(analysis, sink, rows);
}

Session::SessionStatementOutcome Session::ApplyParsedSessionStatement(
    const SessionStatementAnalysis& analysis, MessageSink& sink,
    std::vector<std::vector<std::string>>* rows) {
  if (analysis.kind == SessionStatementKind::ShowSetting) {
    const SettingDefinition* const definition = FindSetting(analysis.canonical);
    const std::string header =
        definition == nullptr ? analysis.setting_name : std::string(definition->name);
    AppendShownSettingRow(out_, {header, DisplayedSessionSetting(analysis.canonical)}, rows);
    return SessionStatementOutcome::Handled;
  }
  if (analysis.kind == SessionStatementKind::RefusedSetting) {
    const SettingDefinition* const definition = FindSetting(analysis.setting_name);
    if (definition != nullptr) {
      std::string sqlstate_text;
      std::string message;
      if (!ContextAllowsSetting(*definition, SessionIsSuperuser(), sqlstate_text, message)) {
        ReportError(sqlstate_text, message, sink);
        return SessionStatementOutcome::Failed;
      }
    }
    ReportError(hyleon::common::kCannotChangeRuntimeParam,
                "parameter \"" + analysis.setting_name + "\" cannot be changed", sink);
    return SessionStatementOutcome::Failed;
  }
  if (analysis.kind == SessionStatementKind::UnknownSetting) {
    ReportError(hyleon::common::kUndefinedObject,
                "unrecognized configuration parameter \"" + analysis.setting_name + "\"", sink);
    return SessionStatementOutcome::Failed;
  }
  auto& setting = analysis.statement->Cast<duckdb::SetStatement>();
  const std::string_view canonical = analysis.canonical;
  if (analysis.local_scope && state_ != TransactionState::InTransaction) {
    AppendNoticeResponse(out_, {"WARNING", hyleon::common::kWarning,
                                "SET LOCAL can only be used in transaction blocks"});
    AppendCommandComplete(out_, SettingTag("SET"));
    return SessionStatementOutcome::Handled;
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
      return SessionStatementOutcome::Failed;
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
    return SessionStatementOutcome::Handled;
  }
  if (setting.set_type == duckdb::SetType::RESET) {
    const std::string previous = SessionSetting(canonical);
    RestoreDefaultSetting(canonical, sink);
    if (SessionSetting(canonical) != DefaultValueFor(defaults_, canonical)) {
      return SessionStatementOutcome::Failed;
    }
    if (analysis.local_scope) {
      RememberTransactionSetting(canonical, previous, std::nullopt);
    } else {
      RememberTransactionSetting(canonical, previous, SessionSetting(canonical));
    }
    AppendCommandComplete(out_, SettingTag(EqualFold(analysis.keyword, "SET") ? "SET" : "RESET"));
    return SessionStatementOutcome::Handled;
  }
  std::string value;
  const auto& variable = setting.Cast<duckdb::SetVariableStatement>();
  FailureReport value_failure;
  const SetValueStatus value_status =
      EvaluateSetVariableValue(connection_, variable, value, value_failure);
  if (value_status == SetValueStatus::Failed) {
    ReportError(value_failure, sink);
    return SessionStatementOutcome::Failed;
  }
  if (value_status == SetValueStatus::NotHandled) {
    return SessionStatementOutcome::NotHandled;
  }
  std::string failure_sqlstate;
  std::string failure_message;
  if (!ApplySessionSettingValue(canonical, value, analysis.local_scope, failure_sqlstate,
                                failure_message)) {
    ReportError(failure_sqlstate, failure_message, sink);
    return SessionStatementOutcome::Failed;
  }
  AppendCommandComplete(out_, SettingTag("SET"));
  if (IsReportedSetting(canonical)) {
    const std::string stored = SessionSetting(canonical);
    AppendParameterStatus(out_, {canonical, stored});
  }
  return SessionStatementOutcome::Handled;
}
bool Session::ApplySessionSetting(std::string_view setting, const std::string& value,
                                  MessageSink& sink) {
  std::string failure_sqlstate;
  std::string failure_message;
  if (!ApplySessionSettingValue(setting, value, false, failure_sqlstate, failure_message)) {
    ReportError(failure_sqlstate, failure_message, sink);
    return false;
  }
  return true;
}

bool Session::ApplySessionSettingValue(std::string_view setting, const std::string& value,
                                       bool is_local, std::string& failure_sqlstate,
                                       std::string& failure_message) {
  const std::string key(setting);
  const std::string previous = SessionSetting(key);
  if (!ValidateAndStoreSessionSetting(key, value, failure_sqlstate, failure_message)) {
    return false;
  }
  if (is_local) {
    RememberTransactionSetting(key, previous, std::nullopt);
  } else {
    RememberTransactionSetting(key, previous, SessionSetting(key));
  }
  return true;
}

bool Session::TrySetConfig(std::string_view name, std::string_view value, bool is_local,
                           std::string& result, std::string& failure_sqlstate,
                           std::string& failure_message) {
  const SettingDefinition* const definition = FindSetting(name);
  if (definition == nullptr) {
    failure_sqlstate = std::string(hyleon::common::kUndefinedObject);
    failure_message = R"(unrecognized configuration parameter ")" + std::string(name) + "\"";
    return false;
  }
  if (!ContextAllowsSetting(*definition, SessionIsSuperuser(), failure_sqlstate, failure_message)) {
    return false;
  }
  if (definition->owner == SettingOwner::Session) {
    const std::string key(definition->name);
    if (!ApplySessionSettingValue(key, std::string(value), is_local, failure_sqlstate,
                                  failure_message)) {
      return false;
    }
    if (IsReportedSetting(key)) {
      AppendParameterStatus(out_, {definition->name, SessionSetting(key)});
    }
    result = DisplayedSessionSetting(key);
    return true;
  }
  const EngineSettingSnapshot before = CurrentEngineSetting(connection_, definition->name);
  const std::string sql = "SET " +
                          duckdb::SQLQuotedIdentifier::ToString(std::string(definition->name)) +
                          " = " + duckdb::SQLString::ToString(std::string(value));
  auto query = connection_.Query(sql);
  if (Failed(query.get())) {
    failure_sqlstate = std::string(hyleon::common::kInvalidParameterValue);
    failure_message = DescribeFailure(query.get(), "the setting could not be changed").message;
    return false;
  }
  if (state_ == TransactionState::InTransaction && before.available) {
    const EngineSettingSnapshot after =
        is_local ? EngineSettingSnapshot{} : CurrentEngineSetting(connection_, definition->name);
    RememberEngineTransactionSetting(definition->name, before.value, before.is_null, is_local,
                                     after.value, !is_local && after.available);
  }
  result = std::string(value);
  return true;
}

}  // namespace hyleon::pgwire
