#include "ai_options.hpp"

#include "duckdb/main/config.hpp"
#include "pgwire/ascii_case.hpp"
#include "session_option.hpp"

namespace duckdb {

void RegisterAIOptions(DatabaseInstance& instance, set_option_callback_t on_set) {
  auto& config = DBConfig::GetConfig(instance);
  for (const auto& option : AI_OPTIONS()) {
    config.AddExtensionOption(Identifier(string(option.name)), string(option.description),
                              LogicalType(option.type), option.default_value, on_set);
  }
}

string GetAISecret(ClientContext& context) {
  return physical_ai::ReadOptionText(context, AI_OPTIONS(), AI_OPTION_SECRET);
}

string GetAIModel(ClientContext& context) {
  return physical_ai::ReadOptionText(context, AI_OPTIONS(), AI_OPTION_MODEL);
}

string GetAIRequestOptions(ClientContext& context) {
  return physical_ai::ReadOptionText(context, AI_OPTIONS(), AI_OPTION_REQUEST_OPTIONS);
}

idx_t GetAIMaxImagesPerCall(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_MAX_IMAGES_PER_CALL);
}

idx_t GetAIHTTPTimeoutSeconds(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_HTTP_TIMEOUT_SECONDS);
}

idx_t GetAIMaxConcurrency(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_MAX_CONCURRENCY);
}

idx_t GetAIConnectTimeoutSeconds(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_CONNECT_TIMEOUT_SECONDS);
}

idx_t GetAITotalTimeoutSeconds(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_TOTAL_TIMEOUT_SECONDS);
}

idx_t GetAIRetries(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_RETRIES);
}

idx_t GetAIRetryBackoffMs(ClientContext& context) {
  return physical_ai::ReadOptionCount(context, AI_OPTIONS(), AI_OPTION_RETRY_BACKOFF_MS);
}

static constexpr const char* AI_OPTION_SYSTEM = "system";

bool IsAIOptionsType(const LogicalType& type) {
  return type.id() == LogicalTypeId::STRUCT;
}

string ReadAISystemPrompt(const Value& options) {
  D_ASSERT(IsAIOptionsType(options.type()));
  const auto& fields = StructType::GetChildTypes(options.type());
  const auto& values = StructValue::GetChildren(options);
  string system_prompt;
  for (idx_t index = 0; index < fields.size(); index++) {
    const auto& name = fields[index].first.GetIdentifierName();
    if (!hyleon::pgwire::EqualFold(name, AI_OPTION_SYSTEM)) {
      throw InvalidInputException("unknown AI option '%s'; the options struct takes only 'system'",
                                  name);
    }
    const auto& value = values[index];
    if (value.IsNull()) {
      continue;
    }
    if (value.type().id() != LogicalTypeId::VARCHAR) {
      throw InvalidInputException("AI option 'system' must be a VARCHAR");
    }
    system_prompt = value.ToString();
  }
  return system_prompt;
}

}
