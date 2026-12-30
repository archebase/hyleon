#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb/common/sql_identifier.hpp"

#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/pg_settings_catalog.hpp"

#include "session_scan.hpp"
#include "sql_escapes.hpp"

namespace hyleon::pgwire {

using namespace ::hyleon::common::text;

enum class SettingOwner : unsigned char {
  Session,
  Deployment,
  Engine,
};

enum class SettingDefault : unsigned char {
  Literal,
  ApplicationName,
  TimeZone,
  ServerVersion,
  SessionUser,
  Superuser,
  ScramIterations,
  ServerVersionNum,
};

enum class SettingValidation : unsigned char {
  None,
  TimeZone,
  Boolean,
  ClientEncoding,
  DateStyle,
  IntervalStyle,
  ExtraFloatDigits,
  StandardConformingStrings,
  PgBool,
  PgInteger,
  PgReal,
  PgEnum,
};

struct SettingDefinition {
  std::string_view name;
  SettingOwner owner = SettingOwner::Session;
  SettingDefault default_kind = SettingDefault::Literal;
  std::string_view literal_default;
  SettingValidation validation = SettingValidation::None;
  bool reported = false;
  bool read_only = false;
  bool list_valued = false;
  PgSettingType value_type = PgSettingType::String;
  PgSettingContext context = PgSettingContext::User;
  std::string_view boot_value = std::string_view{nullptr, 0};
  std::string_view unit = std::string_view{nullptr, 0};
  std::string_view min_value = std::string_view{nullptr, 0};
  std::string_view max_value = std::string_view{nullptr, 0};
  std::string_view enum_values = std::string_view{nullptr, 0};
  std::string_view description = std::string_view{nullptr, 0};
  std::string_view extra_desc = std::string_view{nullptr, 0};
  std::string_view category = std::string_view{nullptr, 0};
  bool show_all = true;
};

constexpr std::array<SettingDefinition, 34> kSettingDefinitions = {{
    {.name = "application_name",
     .default_kind = SettingDefault::ApplicationName,
     .literal_default = "",
     .reported = true},
    {.name = "client_encoding",
     .literal_default = "UTF8",
     .validation = SettingValidation::ClientEncoding,
     .reported = true},
    {.name = "DateStyle",
     .literal_default = "ISO, MDY",
     .validation = SettingValidation::DateStyle,
     .reported = true},
    {.name = "IntervalStyle",
     .literal_default = "postgres",
     .validation = SettingValidation::IntervalStyle,
     .reported = true},
    {.name = "TimeZone",
     .default_kind = SettingDefault::TimeZone,
     .literal_default = "",
     .validation = SettingValidation::TimeZone,
     .reported = true},
    {.name = "server_encoding", .literal_default = "UTF8", .reported = true, .read_only = true},
    {.name = "server_version",
     .default_kind = SettingDefault::ServerVersion,
     .literal_default = "",
     .reported = true,
     .read_only = true},
    {.name = "integer_datetimes", .literal_default = "on", .reported = true, .read_only = true},
    {.name = "standard_conforming_strings",
     .literal_default = "on",
     .validation = SettingValidation::StandardConformingStrings,
     .reported = true},
    {.name = "is_superuser",
     .default_kind = SettingDefault::Superuser,
     .literal_default = "off",
     .reported = true,
     .read_only = true},
    {.name = "session_authorization",
     .default_kind = SettingDefault::SessionUser,
     .literal_default = "",
     .reported = true,
     .read_only = true},
    {.name = "default_transaction_read_only",
     .literal_default = "off",
     .validation = SettingValidation::Boolean,
     .reported = true},
    {.name = "in_hot_standby", .literal_default = "off", .reported = true, .read_only = true},
    {.name = "scram_iterations",
     .default_kind = SettingDefault::ScramIterations,
     .literal_default = "",
     .reported = true,
     .read_only = true},
    {.name = "extra_float_digits",
     .literal_default = "1",
     .validation = SettingValidation::ExtraFloatDigits},
    {.name = "server_version_num",
     .default_kind = SettingDefault::ServerVersionNum,
     .literal_default = "",
     .read_only = true},
    {.name = "max_identifier_length", .literal_default = "63", .read_only = true},
    {.name = "search_path",
     .owner = SettingOwner::Engine,
     .literal_default = "",
     .list_valued = true},
    {.name = "hyleon_metadata_backend", .owner = SettingOwner::Deployment, .literal_default = ""},
    {.name = "hyleon_metadata_path", .owner = SettingOwner::Deployment, .literal_default = ""},
    {.name = "hyleon_metadata_dsn", .owner = SettingOwner::Deployment, .literal_default = ""},
    {.name = "hyleon_metadata_pool_size", .owner = SettingOwner::Deployment, .literal_default = ""},
    {.name = "lance_writer_cache_enabled",
     .owner = SettingOwner::Deployment,
     .literal_default = "",
     .read_only = true},
    {.name = "lance_writer_cache_max_entries",
     .owner = SettingOwner::Deployment,
     .literal_default = "",
     .read_only = true},
    {.name = "active_grammar_extensions", .owner = SettingOwner::Deployment, .literal_default = ""},
    {.name = "jit", .literal_default = "off", .validation = SettingValidation::PgBool},
    {.name = "role", .literal_default = "none", .read_only = true},
}};

const std::vector<SettingDefinition>& SettingDefinitions();

const SettingDefinition* FindSetting(std::string_view name);

bool ContextAllowsSetting(const SettingDefinition& definition, bool is_superuser,
                          std::string& sqlstate, std::string& message);

bool ParseSettingValue(const SettingDefinition& definition, std::string_view raw,
                       std::string& base_value, std::string& display_value, std::string& error);

std::string FormatSettingDisplay(const SettingDefinition& definition, std::string_view base_value);

std::string EffectiveSettingDefault(const SettingDefinition& definition);

inline auto SessionSettings() {
  return SettingDefinitions() | std::views::filter([](const SettingDefinition& definition) {
           return definition.owner == SettingOwner::Session;
         });
}

inline auto MutableSessionSettings() {
  return SettingDefinitions() | std::views::filter([](const SettingDefinition& definition) {
           return definition.owner == SettingOwner::Session && !definition.read_only &&
                  definition.context == PgSettingContext::User;
         });
}

inline auto ReportedSettings() {
  return SettingDefinitions() | std::views::filter([](const SettingDefinition& definition) {
           return definition.reported;
         });
}

inline std::string_view CanonicalSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->owner == SettingOwner::Session ? definition->name
                                                                             : std::string_view();
}

inline bool IsReportedSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->reported;
}

inline bool IsListValuedSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->list_valued;
}

inline std::string QuoteSettingValue(std::string_view value) {
  std::string quoted;
  AppendQuoteDoubled(value, '\'', quoted);
  return quoted;
}

inline std::string SetTimeZoneSql(std::string_view zone) {
  return "SET TimeZone=" + duckdb::SQLString::ToString(std::string(zone));
}

inline bool IsReadOnlySetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->read_only;
}

inline bool IsDeploymentOwnedSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->owner == SettingOwner::Deployment;
}

inline uint32_t ServerVersionNumOf(uint32_t major, uint32_t minor) {
  return major * 10000 + minor;
}

inline uint32_t ParseServerVersionNum(std::string_view version) {
  const size_t dot = version.find('.');
  const std::string_view major_text = version.substr(0, dot);
  const std::string_view minor_text =
      dot == std::string_view::npos ? std::string_view() : version.substr(dot + 1);
  uint32_t major = 0;
  if (!major_text.empty() && !ParseDecimalInteger(major_text, major)) {
    return 0;
  }
  uint32_t minor = 0;
  if (!minor_text.empty() && !ParseDecimalInteger(minor_text, minor)) {
    return 0;
  }
  return ServerVersionNumOf(major, minor);
}

inline bool UnquoteSettingValue(std::string_view value, std::string& unquoted) {
  unquoted.clear();
  return DecodeSqlLiteral(TrimSpace(value), SqlLiteralKind::String, unquoted);
}

inline std::string EncodeSettingList(const std::vector<std::string>& elements) {
  std::string encoded;
  for (const auto& element : elements) {
    if (!encoded.empty()) {
      encoded.push_back(',');
    }
    if (element.find_first_of(".,\"") == std::string::npos) {
      encoded += element;
      continue;
    }
    AppendQuotedIdentifier(element, encoded);
  }
  return encoded;
}

inline bool SplitSettingList(std::string_view value, std::vector<std::string>& elements) {
  elements.clear();
  for (const auto& piece : SplitTopLevel(value, ',')) {
    std::string element;
    if (!UnquoteSettingValue(piece, element)) {
      return false;
    }
    elements.push_back(std::move(element));
  }
  return true;
}

}
