#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/pg_settings_catalog.hpp"
#include "hyleon/pgwire/session.hpp"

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

#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/session_settings.hpp"
#include "detail/session_settings_internal.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {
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
    return;
  }
  const SessionLayerSnapshot current = CurrentSessionLayerSetting(connection_, setting);
  if (current.available) {
    undo.session_layer_updated = true;
    undo.session_layer_updated_is_set = current.is_set;
    undo.session_layer_updated_value = current.value;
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
        if (!rollback && undo.session_layer_updated) {
          previous.is_set = undo.session_layer_updated_is_set;
          previous.value = undo.session_layer_updated_value;
        } else {
          previous.is_set = undo.had_session_layer_value;
          previous.value = undo.session_layer_value;
        }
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
  if (const auto failure = ApplyRestoredSessionSetting(setting, value)) {
    LogServerDiagnostic("could not restore the session setting ", key, " to ", value, ": ",
                        failure->message);
  }
}

std::optional<FailureReport> Session::ApplyRestoredSessionSetting(std::string_view setting,
                                                                  const std::string& value) {
  const std::string key(setting);
  if (hyleon::common::EqualFold(setting, "TimeZone")) {
    auto result = connection_.Query(SetTimeZoneSql(value));
    if (Failed(result.get())) {
      return DescribeFailure(result.get(), "the setting could not be restored");
    }
  }
  settings_[key] = value;
  SyncEngineSessionSetting(key, value);
  if (IsReportedSetting(setting)) {
    AppendParameterStatus(out_, {setting, value});
  }
  return std::nullopt;
}

void Session::RestoreDefaultSetting(std::string_view setting, MessageSink& sink) {
  const std::string key(setting);
  const std::string value = DefaultValueFor(defaults_, setting);
  if (settings_[key] == value) {
    return;
  }
  if (const auto failure = ApplyRestoredSessionSetting(setting, value)) {
    ReportError(*failure, sink);
  }
}

void Session::RestoreDefaultSettings(MessageSink& sink) {
  for (const auto& definition : MutableSessionSettings()) {
    RestoreDefaultSetting(definition.name, sink);
  }
}

void Session::ShowAllSettings(std::vector<std::vector<std::string>>* rows) {
  std::map<std::string, std::pair<std::string, std::string>, std::less<>> shown;
  for (const auto& metadata : PgSettingMetadataEntries()) {
    if (!metadata.show_all) {
      continue;
    }
    const SettingDefinition* const definition = FindSetting(metadata.name);
    if (definition == nullptr || definition->owner == SettingOwner::Deployment) {
      continue;
    }
    std::string display;
    if (definition->owner == SettingOwner::Session) {
      display = FormatSettingDisplay(*definition, SessionSetting(definition->name));
    } else {
      display = FormatSettingDisplay(*definition, CurrentSearchPath(connection_));
    }
    shown[std::string(definition->name)] = {std::move(display),
                                            std::string(definition->description)};
  }
  if (rows != nullptr) {
    for (const auto& entry : shown) {
      rows->push_back({entry.first, entry.second.first, entry.second.second});
    }
    return;
  }
  AppendRowDescription(out_, {TextField("name"), TextField("setting"), TextField("description")});
  for (const auto& entry : shown) {
    std::string error;
    if (!AppendRowTextFields(out_, {entry.first, entry.second.first, entry.second.second}, error)) {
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

}  // namespace hyleon::pgwire
