#include "hyleon/auth/access_control.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/session_identity.hpp"

#include <duckdb/main/client_config.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/config.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "detail/session_settings.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

std::string Session::SessionSetting(std::string_view name) const {
  const std::string_view canonical = CanonicalSetting(name);
  if (canonical.empty()) {
    return {};
  }
  const auto entry = settings_.find(canonical);
  return entry == settings_.end() ? std::string() : entry->second;
}

void Session::SyncEngineSessionSetting(std::string_view name, const std::string& value) const {
  if (connection_.context == nullptr) {
    return;
  }
  if (hyleon::common::EqualFold(name, "TimeZone") ||
      hyleon::common::EqualFold(name, "search_path")) {
    return;
  }
  auto& context = *connection_.context;
  auto& config = duckdb::DBConfig::GetConfig(context);
  duckdb::optional_ptr<const duckdb::ConfigurationOption> option;
  const auto index = config.TryGetSettingIndex(duckdb::Identifier(std::string(name)), option);
  if (!index.IsValid()) {
    return;
  }
  if (option && std::string_view(option->parameter_type) != "VARCHAR") {
    return;
  }
  duckdb::ClientConfig::GetConfig(context).user_settings.SetUserSetting(index.GetIndex(),
                                                                        duckdb::Value(value));
}

void Session::SyncStartupSessionSettings() {
  for (const auto& definition : SessionSettings()) {
    if (definition.default_kind == SettingDefault::Literal &&
        definition.literal_default == definition.boot_value) {
      continue;
    }
    SyncEngineSessionSetting(definition.name, SessionSetting(definition.name));
  }
}

std::string Session::DisplayedSessionSetting(std::string_view name) const {
  const SettingDefinition* const definition = FindSetting(name);
  std::string value = SessionSetting(name);
  if (definition == nullptr) {
    return value;
  }
  return FormatSettingDisplay(*definition, value);
}

bool Session::SessionIsSuperuser() const {
  if (connection_.context != nullptr) {
    const auto* identity = ::hyleon::pgwire::FindSessionIdentity(*connection_.context);
    if (identity != nullptr && identity->authenticated && !identity->admin &&
        identity->role_id > 0) {
      return ::hyleon::auth::IsSuperuser(*connection_.context);
    }
  }
  return hyleon::common::EqualFold(SessionSetting("is_superuser"), "on");
}

namespace {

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

}  // namespace

bool Session::ValidateAndStoreSessionSetting(std::string_view setting, const std::string& value,
                                             std::string& failure_sqlstate,
                                             std::string& failure_message) {
  const SettingDefinition* const definition = FindSetting(setting);
  const SettingValidation validation =
      definition == nullptr ? SettingValidation::None : definition->validation;
  const std::string key(setting);
  std::string stored;
  switch (validation) {
    case SettingValidation::TimeZone: {
      auto result = connection_.Query(SetTimeZoneSql(value));
      if (Failed(result.get())) {
        const FailureReport report = DescribeFailure(result.get(), "the TimeZone could not be set");
        auto current = connection_.Query("SELECT current_setting('TimeZone')");
        if (Failed(current.get()) || current->ColumnCount() == 0) {
          failure_sqlstate = std::string(report.sqlstate);
          failure_message = report.message;
          return false;
        }
        const std::string in_effect = FirstValue(*current).ToString();
        if (!hyleon::common::EqualFold(in_effect, value)) {
          failure_sqlstate = std::string(hyleon::common::kInvalidParameterValue);
          failure_message = R"(invalid value for parameter "TimeZone": ")" + value + "\"";
          return false;
        }
      }
      stored = value;
      break;
    }
    case SettingValidation::Boolean: {
      const std::optional<bool> parsed = ParseBoolTextOption(value);
      if (!parsed.has_value()) {
        failure_sqlstate = std::string(hyleon::common::kInvalidParameterValue);
        failure_message =
            R"(invalid value for parameter "default_transaction_read_only": ")" + value + "\"";
        return false;
      }
      stored = *parsed ? "on" : "off";
      break;
    }
    case SettingValidation::ClientEncoding:
      if (!hyleon::common::EqualFold(value, "UTF8") &&
          !hyleon::common::EqualFold(value, "UNICODE")) {
        failure_sqlstate = std::string(hyleon::common::kFeatureNotSupported);
        failure_message = "only the UTF8 client encoding is supported by this server";
        return false;
      }
      stored = "UTF8";
      break;
    case SettingValidation::DateStyle:
      if (!hyleon::common::EqualFold(value, "ISO") &&
          !hyleon::common::EqualFold(value, "ISO, MDY")) {
        failure_sqlstate = std::string(hyleon::common::kFeatureNotSupported);
        failure_message = "only the ISO date style is supported by this server";
        return false;
      }
      stored = value;
      break;
    case SettingValidation::IntervalStyle:
      if (!hyleon::common::EqualFold(value, "postgres")) {
        failure_sqlstate = std::string(hyleon::common::kFeatureNotSupported);
        failure_message = "only the postgres interval style is supported by this server";
        return false;
      }
      stored = value;
      break;
    case SettingValidation::ExtraFloatDigits: {
      int digits = 0;
      if (!ParseExtraFloatDigits(value, digits)) {
        failure_sqlstate = std::string(hyleon::common::kInvalidParameterValue);
        failure_message = R"(invalid value for parameter "extra_float_digits": ")" + value + "\"";
        return false;
      }
      stored = std::to_string(digits);
      break;
    }
    case SettingValidation::StandardConformingStrings: {
      const std::optional<bool> parsed = ParseBoolTextOption(value);
      if (parsed.has_value() && *parsed) {
        stored = "on";
        break;
      }
      if (parsed.has_value()) {
        failure_sqlstate = std::string(hyleon::common::kFeatureNotSupported);
        failure_message = "only standard_conforming_strings=on is supported by this server";
        return false;
      }
      failure_sqlstate = std::string(hyleon::common::kInvalidParameterValue);
      failure_message =
          R"(invalid value for parameter "standard_conforming_strings": ")" + value + "\"";
      return false;
    }
    case SettingValidation::PgBool:
    case SettingValidation::PgInteger:
    case SettingValidation::PgReal:
    case SettingValidation::PgEnum: {
      if (definition == nullptr) {
        stored = value;
        break;
      }
      std::string display;
      std::string error;
      if (!ParseSettingValue(*definition, value, stored, display, error)) {
        failure_sqlstate = std::string(hyleon::common::kInvalidParameterValue);
        failure_message = error;
        return false;
      }
      break;
    }
    case SettingValidation::None:
      stored = value;
      break;
  }
  settings_[key] = stored;
  SyncEngineSessionSetting(key, stored);
  return true;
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

}  // namespace hyleon::pgwire
