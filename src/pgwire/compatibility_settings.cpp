#include "hyleon/pgwire/compatibility_settings.hpp"

#include <duckdb/common/enums/set_scope.hpp>
#include <duckdb/common/exception.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/config.hpp>
#include <string>

#include "detail/session_settings.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {
namespace {

void SetJit([[maybe_unused]] duckdb::ClientContext& context,
            [[maybe_unused]] duckdb::SetScope scope, duckdb::Value& parameter) {
  const std::string text = parameter.ToString();
  if (!ParseBoolTextOption(text).has_value()) {
    throw duckdb::InvalidInputException("parameter \"jit\" requires a Boolean value");
  }
}

}

void RegisterCompatibilitySettings(duckdb::DBConfig& config) {
  config.AddExtensionOption(
      "jit", "PostgreSQL compatibility: JIT compilation, which this server does not have",
      duckdb::LogicalType::VARCHAR, duckdb::Value("off"), SetJit);
  for (const auto& definition : SettingDefinitions()) {
    if (definition.owner != SettingOwner::Session || definition.name.empty()) {
      continue;
    }
    if (EqualFold(definition.name, "TimeZone") || EqualFold(definition.name, "search_path") ||
        EqualFold(definition.name, "jit")) {
      continue;
    }
    const duckdb::Identifier identifier(std::string(definition.name));
    if (duckdb::DBConfig::GetOptionByName(identifier)) {
      continue;
    }
    const std::string description = definition.description.empty()
                                        ? std::string("PostgreSQL compatibility parameter")
                                        : std::string(definition.description);
    config.AddExtensionOption(identifier, description, duckdb::LogicalType::VARCHAR,
                              duckdb::Value(EffectiveSettingDefault(definition)));
  }
}

}
