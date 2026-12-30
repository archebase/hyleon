#include "detail/session_settings.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/pgwire/pg_settings_catalog.hpp"
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

namespace {

SettingValidation ValidationFor(PgSettingType type) {
  switch (type) {
    case PgSettingType::Bool:
      return SettingValidation::PgBool;
    case PgSettingType::Integer:
      return SettingValidation::PgInteger;
    case PgSettingType::Real:
      return SettingValidation::PgReal;
    case PgSettingType::Enum:
      return SettingValidation::PgEnum;
    case PgSettingType::String:
      break;
  }
  return SettingValidation::None;
}

SettingDefinition DefinitionFromMetadata(const PgSettingMetadata& metadata) {
  SettingDefinition definition;
  definition.name = metadata.name;
  definition.owner = SettingOwner::Session;
  definition.default_kind = SettingDefault::Literal;
  definition.literal_default = metadata.boot_value;
  definition.validation = ValidationFor(metadata.type);
  definition.value_type = metadata.type;
  definition.context = metadata.context;
  definition.boot_value = metadata.boot_value;
  definition.unit = metadata.unit;
  definition.min_value = metadata.min_value;
  definition.max_value = metadata.max_value;
  definition.enum_values = metadata.enum_values;
  definition.description = metadata.short_desc;
  definition.extra_desc = metadata.extra_desc;
  definition.category = metadata.category;
  definition.show_all = metadata.show_all;
  return definition;
}

std::vector<SettingDefinition> BuildSettingDefinitions() {
  std::vector<SettingDefinition> definitions;
  definitions.reserve(PgSettingMetadataEntries().size() + kSettingDefinitions.size());
  for (const auto& metadata : PgSettingMetadataEntries()) {
    definitions.push_back(DefinitionFromMetadata(metadata));
  }
  for (const auto& override : kSettingDefinitions) {
    const auto matching = std::find_if(definitions.begin(), definitions.end(),
                                       [&](const SettingDefinition& definition) {
                                         return EqualFold(definition.name, override.name);
                                       });
    if (matching == definitions.end()) {
      definitions.push_back(override);
      continue;
    }
    SettingDefinition& definition = *matching;
    definition.owner = override.owner;
    definition.default_kind = override.default_kind;
    if (override.default_kind != SettingDefault::Literal || !override.literal_default.empty()) {
      definition.literal_default = override.literal_default;
    }
    if (override.validation != SettingValidation::None) {
      definition.validation = override.validation;
    }
    if (override.reported) {
      definition.reported = true;
    }
    if (override.read_only) {
      definition.read_only = true;
    }
    if (override.list_valued) {
      definition.list_valued = true;
    }
  }
  return definitions;
}

std::string_view TrimSpace(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' ||
                           text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' ||
                           text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

std::string AsLower(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (const char c : text) {
    result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return result;
}

bool ParseInt64(std::string_view text, int64_t& value) {
  text = TrimSpace(text);
  if (text.empty()) {
    return false;
  }
  if (text.front() == '+') {
    text.remove_prefix(1);
    if (text.empty()) {
      return false;
    }
  }
  int64_t parsed = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size()) {
    return false;
  }
  value = parsed;
  return true;
}

bool ParseDouble(std::string_view text, double& value) {
  text = TrimSpace(text);
  if (text.empty()) {
    return false;
  }
  const std::string copy(text);
  char* end = nullptr;
  errno = 0;
  const double parsed = std::strtod(copy.c_str(), &end);
  if (errno == ERANGE || end == copy.c_str() || *end != '\0') {
    return false;
  }
  value = parsed;
  return true;
}

std::string FormatDouble(double value) {
  std::array<char, 64> buffer{};
  const int written = std::snprintf(buffer.data(), buffer.size(), "%.17g", value);
  if (written <= 0) {
    return {};
  }
  return {buffer.data(), static_cast<size_t>(written)};
}

std::vector<std::string_view> SplitEnumValues(std::string_view text) {
  std::vector<std::string_view> values;
  if (text.size() < 2 || text.front() != '{' || text.back() != '}') {
    return values;
  }
  size_t position = 1;
  while (position + 1 < text.size()) {
    if (text[position] == ',') {
      position++;
      continue;
    }
    if (text[position] == '"') {
      position++;
      const size_t start = position;
      while (position < text.size() && text[position] != '"') {
        position++;
      }
      values.push_back(text.substr(start, position - start));
      if (position < text.size()) {
        position++;
      }
      continue;
    }
    const size_t start = position;
    while (position < text.size() && text[position] != ',' && text[position] != '}') {
      position++;
    }
    values.push_back(text.substr(start, position - start));
  }
  return values;
}

struct NumberWithSuffix {
  double number = 0;
  std::string suffix;
  bool ok = false;
};

NumberWithSuffix ParseNumberWithSuffix(std::string_view raw) {
  NumberWithSuffix result;
  raw = TrimSpace(raw);
  if (raw.empty()) {
    return result;
  }
  const std::string copy(raw);
  char* end = nullptr;
  errno = 0;
  result.number = std::strtod(copy.c_str(), &end);
  if (errno == ERANGE || end == copy.c_str()) {
    return result;
  }
  result.suffix = std::string(TrimSpace(std::string_view(end)));
  result.ok = true;
  return result;
}

int64_t BaseBytesPerUnit(std::string_view unit) {
  if (unit == "B") {
    return 1;
  }
  if (unit == "kB") {
    return 1024;
  }
  if (unit == "MB") {
    return 1024LL * 1024;
  }
  if (unit == "8kB") {
    return 8192;
  }
  return 0;
}

int64_t SuffixBytes(std::string_view suffix) {
  const std::string lower = AsLower(suffix);
  if (lower == "b" || lower == "bytes") {
    return 1;
  }
  if (lower == "kb") {
    return 1024;
  }
  if (lower == "mb") {
    return 1024LL * 1024;
  }
  if (lower == "gb") {
    return 1024LL * 1024 * 1024;
  }
  if (lower == "tb") {
    return 1024LL * 1024 * 1024 * 1024;
  }
  return 0;
}

int64_t BaseMicrosecondsPerUnit(std::string_view unit) {
  if (unit == "us") {
    return 1;
  }
  if (unit == "ms") {
    return 1000;
  }
  if (unit == "s") {
    return 1000000;
  }
  if (unit == "min") {
    return 60LL * 1000000;
  }
  return 0;
}

int64_t SuffixMicroseconds(std::string_view suffix) {
  const std::string lower = AsLower(suffix);
  if (lower == "us") {
    return 1;
  }
  if (lower == "ms") {
    return 1000;
  }
  if (lower == "s") {
    return 1000000;
  }
  if (lower == "min") {
    return 60LL * 1000000;
  }
  if (lower == "h") {
    return 3600LL * 1000000;
  }
  if (lower == "d") {
    return 86400LL * 1000000;
  }
  return 0;
}

bool ValidateNumericRange(const SettingDefinition& definition, double value, std::string& error) {
  if (!definition.min_value.empty()) {
    double minimum = 0;
    if (!ParseDouble(definition.min_value, minimum) || value < minimum) {
      error = "invalid value for parameter \"" + std::string(definition.name) +
              "\": " + FormatDouble(value);
      return false;
    }
  }
  if (!definition.max_value.empty()) {
    double maximum = 0;
    if (!ParseDouble(definition.max_value, maximum) || value > maximum) {
      error = "invalid value for parameter \"" + std::string(definition.name) +
              "\": " + FormatDouble(value);
      return false;
    }
  }
  return true;
}

bool ParseIntegerSetting(const SettingDefinition& definition, std::string_view raw,
                         std::string& base_value, std::string& error) {
  int64_t base = 0;
  if (definition.unit.empty()) {
    if (!ParseInt64(raw, base)) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
  } else if (BaseBytesPerUnit(definition.unit) != 0) {
    const NumberWithSuffix parsed = ParseNumberWithSuffix(raw);
    if (!parsed.ok) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
    double converted = parsed.number;
    if (!parsed.suffix.empty()) {
      const int64_t suffix_bytes = SuffixBytes(parsed.suffix);
      if (suffix_bytes == 0) {
        error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
                std::string(raw) + "\"";
        return false;
      }
      converted = parsed.number * static_cast<double>(suffix_bytes) /
                  static_cast<double>(BaseBytesPerUnit(definition.unit));
    }
    if (!std::isfinite(converted) || converted < static_cast<double>(INT64_MIN) ||
        converted > static_cast<double>(INT64_MAX)) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
    base = static_cast<int64_t>(std::llround(converted));
  } else if (BaseMicrosecondsPerUnit(definition.unit) != 0) {
    const NumberWithSuffix parsed = ParseNumberWithSuffix(raw);
    if (!parsed.ok) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
    double converted = parsed.number;
    if (!parsed.suffix.empty()) {
      const int64_t suffix_us = SuffixMicroseconds(parsed.suffix);
      if (suffix_us == 0) {
        error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
                std::string(raw) + "\"";
        return false;
      }
      converted = parsed.number * static_cast<double>(suffix_us) /
                  static_cast<double>(BaseMicrosecondsPerUnit(definition.unit));
    }
    if (!std::isfinite(converted) || converted < static_cast<double>(INT64_MIN) ||
        converted > static_cast<double>(INT64_MAX)) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
    base = static_cast<int64_t>(std::llround(converted));
  } else {
    error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
            std::string(raw) + "\"";
    return false;
  }
  if (!ValidateNumericRange(definition, static_cast<double>(base), error)) {
    return false;
  }
  base_value = std::to_string(base);
  return true;
}

bool ParseRealSetting(const SettingDefinition& definition, std::string_view raw,
                      std::string& base_value, std::string& error) {
  double base = 0;
  if (definition.unit.empty()) {
    if (!ParseDouble(raw, base)) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
  } else {
    const NumberWithSuffix parsed = ParseNumberWithSuffix(raw);
    if (!parsed.ok) {
      error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
              std::string(raw) + "\"";
      return false;
    }
    base = parsed.number;
    if (!parsed.suffix.empty()) {
      if (BaseBytesPerUnit(definition.unit) != 0) {
        const int64_t suffix_bytes = SuffixBytes(parsed.suffix);
        if (suffix_bytes == 0) {
          error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
                  std::string(raw) + "\"";
          return false;
        }
        base = parsed.number * static_cast<double>(suffix_bytes) /
               static_cast<double>(BaseBytesPerUnit(definition.unit));
      } else if (BaseMicrosecondsPerUnit(definition.unit) != 0) {
        const int64_t suffix_us = SuffixMicroseconds(parsed.suffix);
        if (suffix_us == 0) {
          error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
                  std::string(raw) + "\"";
          return false;
        }
        base = parsed.number * static_cast<double>(suffix_us) /
               static_cast<double>(BaseMicrosecondsPerUnit(definition.unit));
      } else {
        error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
                std::string(raw) + "\"";
        return false;
      }
    }
  }
  if (!std::isfinite(base) || !ValidateNumericRange(definition, base, error)) {
    return false;
  }
  base_value = FormatDouble(base);
  return true;
}

bool ParseEnumSetting(const SettingDefinition& definition, std::string_view raw,
                      std::string& base_value, std::string& error) {
  const std::string_view candidate = TrimSpace(raw);
  for (const std::string_view value : SplitEnumValues(definition.enum_values)) {
    if (EqualFold(candidate, value)) {
      base_value = std::string(value);
      return true;
    }
  }
  error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
          std::string(raw) + "\"";
  return false;
}

std::string FormatMemoryDisplay(std::string_view unit, double base) {
  const int64_t base_bytes = BaseBytesPerUnit(unit);
  if (base_bytes == 0) {
    return FormatDouble(base);
  }
  if (base == 0) {
    return "0";
  }
  if (base < 0) {
    return FormatDouble(base);
  }
  const double bytes = base * static_cast<double>(base_bytes);
  static constexpr std::array<const char*, 4> kUnits = {"TB", "GB", "MB", "kB"};
  static constexpr std::array<double, 4> kFactors = {
      1024.0 * 1024 * 1024 * 1024,
      1024.0 * 1024 * 1024,
      1024.0 * 1024,
      1024.0,
  };
  for (size_t index = 0; index < kFactors.size(); index++) {
    const double factor = kFactors.at(index);
    if (bytes >= factor && std::fmod(bytes, factor) == 0.0) {
      return FormatDouble(bytes / factor) + kUnits.at(index);
    }
  }
  if (bytes >= 1024.0 && std::fmod(bytes, 1024.0) == 0.0) {
    return FormatDouble(bytes / 1024.0) + "kB";
  }
  return FormatDouble(bytes) + "B";
}

std::string FormatTimeDisplay(std::string_view unit, double base) {
  const int64_t base_us = BaseMicrosecondsPerUnit(unit);
  if (base_us == 0) {
    return FormatDouble(base);
  }
  if (base == 0) {
    return "0";
  }
  if (base < 0) {
    return FormatDouble(base);
  }
  const double micros = base * static_cast<double>(base_us);
  struct TimeUnit {
    const char* name;
    double factor;
  };
  static constexpr std::array<TimeUnit, 6> kUnits = {
      TimeUnit{"d", 86400.0 * 1000000}, TimeUnit{"h", 3600.0 * 1000000},
      TimeUnit{"min", 60.0 * 1000000},  TimeUnit{"s", 1000000.0},
      TimeUnit{"ms", 1000.0},           TimeUnit{"us", 1.0},
  };
  for (const auto& candidate : kUnits) {
    if (micros >= candidate.factor && std::fmod(micros, candidate.factor) == 0.0) {
      return FormatDouble(micros / candidate.factor) + candidate.name;
    }
  }
  return FormatDouble(micros) + "us";
}

}

const std::vector<SettingDefinition>& SettingDefinitions() {
  static const std::vector<SettingDefinition> definitions = BuildSettingDefinitions();
  return definitions;
}

const SettingDefinition* FindSetting(std::string_view name) {
  for (const auto& definition : SettingDefinitions()) {
    if (EqualFold(definition.name, name)) {
      return &definition;
    }
  }
  return nullptr;
}

std::string EffectiveSettingDefault(const SettingDefinition& definition) {
  switch (definition.default_kind) {
    case SettingDefault::ApplicationName:
      return {};
    case SettingDefault::TimeZone:
      return "UTC";
    case SettingDefault::ServerVersion:
      return "16.0";
    case SettingDefault::SessionUser:
      return "hyleon";
    case SettingDefault::Superuser:
      return "off";
    case SettingDefault::ScramIterations:
      return "4096";
    case SettingDefault::ServerVersionNum:
      return "160000";
    case SettingDefault::Literal:
      break;
  }
  return std::string(definition.literal_default);
}

bool ContextAllowsSetting(const SettingDefinition& definition, bool is_superuser,
                          std::string& sqlstate, std::string& message) {
  const std::string name(definition.name);
  if (definition.owner == SettingOwner::Deployment || definition.read_only) {
    sqlstate = std::string(sqlstate::kCannotChangeRuntimeParam);
    message = "parameter \"" + name + "\" cannot be changed";
    return false;
  }
  switch (definition.context) {
    case PgSettingContext::Internal:
      sqlstate = std::string(sqlstate::kCannotChangeRuntimeParam);
      message = "parameter \"" + name + "\" cannot be changed";
      return false;
    case PgSettingContext::Postmaster:
    case PgSettingContext::Backend:
    case PgSettingContext::SuperuserBackend:
      sqlstate = std::string(sqlstate::kCannotChangeRuntimeParam);
      message = "parameter \"" + name + "\" cannot be changed without restarting the server";
      return false;
    case PgSettingContext::Sighup:
      sqlstate = std::string(sqlstate::kCannotChangeRuntimeParam);
      message = "parameter \"" + name + "\" cannot be changed now";
      return false;
    case PgSettingContext::Superuser:
      if (!is_superuser) {
        sqlstate = std::string(sqlstate::kInsufficientPrivilege);
        message = "permission denied to set parameter \"" + name + "\"";
        return false;
      }
      break;
    case PgSettingContext::User:
      break;
  }
  return true;
}

bool ParseSettingValue(const SettingDefinition& definition, std::string_view raw,
                       std::string& base_value, std::string& display_value, std::string& error) {
  switch (definition.value_type) {
    case PgSettingType::Bool: {
      const std::optional<bool> parsed = ParseBoolTextOption(raw);
      if (!parsed.has_value()) {
        error = "invalid value for parameter \"" + std::string(definition.name) + "\": \"" +
                std::string(raw) + "\"";
        return false;
      }
      base_value = *parsed ? "on" : "off";
      display_value = base_value;
      return true;
    }
    case PgSettingType::Integer:
      if (!ParseIntegerSetting(definition, raw, base_value, error)) {
        return false;
      }
      display_value = FormatSettingDisplay(definition, base_value);
      return true;
    case PgSettingType::Real:
      if (!ParseRealSetting(definition, raw, base_value, error)) {
        return false;
      }
      display_value = FormatSettingDisplay(definition, base_value);
      return true;
    case PgSettingType::Enum:
      if (!ParseEnumSetting(definition, raw, base_value, error)) {
        return false;
      }
      display_value = base_value;
      return true;
    case PgSettingType::String:
      base_value = std::string(raw);
      display_value = base_value;
      return true;
  }
  return false;
}

std::string FormatSettingDisplay(const SettingDefinition& definition, std::string_view base_value) {
  if (definition.unit.empty() || base_value.empty()) {
    return std::string(base_value);
  }
  double numeric = 0;
  if (!ParseDouble(base_value, numeric)) {
    return std::string(base_value);
  }
  if (BaseBytesPerUnit(definition.unit) != 0) {
    return FormatMemoryDisplay(definition.unit, numeric);
  }
  if (BaseMicrosecondsPerUnit(definition.unit) != 0) {
    return FormatTimeDisplay(definition.unit, numeric);
  }
  return std::string(base_value);
}

}
