#include "duckdb/hyleon/functions/ai/ai_options.hpp"

#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/main/config.hpp"
#include "hyleon/common/text/ascii_case.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::ai {

void RegisterAIOptions(DatabaseInstance& instance, set_option_callback_t on_set) {
  auto& config = DBConfig::GetConfig(instance);
  for (const auto& option : AI_OPTIONS()) {
    config.AddExtensionOption(Identifier(string(option.name)), string(option.description),
                              LogicalType(option.type), option.default_value, on_set);
  }
}

string GetAISecret(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionText(context, AI_OPTIONS(), kAiOptionSecret);
}

string GetAIModel(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionText(context, AI_OPTIONS(), kAiOptionModel);
}

string GetAIRequestOptions(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionText(context, AI_OPTIONS(), kAiOptionRequestOptions);
}

idx_t GetAIMaxImagesPerCall(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(),
                                                    kAiOptionMaxImagesPerCall);
}

idx_t GetAIHTTPTimeoutSeconds(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(),
                                                    kAiOptionHttpTimeoutSeconds);
}

idx_t GetAIMaxConcurrency(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(), kAiOptionMaxConcurrency);
}

idx_t GetAIConnectTimeoutSeconds(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(),
                                                    kAiOptionConnectTimeoutSeconds);
}

idx_t GetAITotalTimeoutSeconds(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(),
                                                    kAiOptionTotalTimeoutSeconds);
}

idx_t GetAIRetries(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(), kAiOptionRetries);
}

idx_t GetAIRetryBackoffMs(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionCount(context, AI_OPTIONS(), kAiOptionRetryBackoffMs);
}

static constexpr const char* kAiOptionSystem = "system";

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
    if (!::hyleon::common::text::EqualFold(name, kAiOptionSystem)) {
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
