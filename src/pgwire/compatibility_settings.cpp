#include "pgwire/compatibility_settings.hpp"

#include <duckdb/common/enums/set_scope.hpp>
#include <duckdb/common/exception.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/config.hpp>
#include <string>

#include "pgwire/bool_text.hpp"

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
}

}
