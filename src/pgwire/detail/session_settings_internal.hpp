#pragma once

#include <map>
#include <string>
#include <string_view>

#include "duckdb.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"
#include "hyleon/pgwire/types.hpp"
#include "hyleon/pgwire/values.hpp"

namespace hyleon::pgwire::detail {

using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;

using SettingMap = std::map<std::string, std::string, std::less<>>;

inline std::string DefaultValueFor(const SettingMap& defaults, std::string_view setting) {
  const auto entry = defaults.find(setting);
  return entry == defaults.end() ? std::string() : entry->second;
}

inline FieldDescription TextField(std::string name) {
  FieldDescription field;
  field.name = std::move(name);
  field.type_oid = pg_oid::kText;
  field.type_size = -1;
  field.type_modifier = -1;
  return field;
}

inline constexpr std::string_view kSearchPathSetting = "search_path";

inline bool IsSearchPathSetting(std::string_view name) {
  return EqualFold(name, kSearchPathSetting) || EqualFold(name, "schema");
}

inline bool IsSessionScopedEngineSetting(const duckdb::Connection& connection,
                                         std::string_view name) {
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

inline bool IsGlobalScopedEngineSetting(const duckdb::Connection& connection,
                                        std::string_view name) {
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

inline SessionLayerSnapshot CurrentSessionLayerSetting(const duckdb::Connection& connection,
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

inline void RestoreSessionLayerSetting(duckdb::Connection& connection, std::string_view name,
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

inline std::string CurrentSearchPath(duckdb::Connection& connection) {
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

inline EngineSettingSnapshot CurrentEngineSetting(duckdb::Connection& connection,
                                                  std::string_view name) {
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

inline void RestoreEngineSetting(duckdb::Connection& connection, std::string_view name,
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

}
