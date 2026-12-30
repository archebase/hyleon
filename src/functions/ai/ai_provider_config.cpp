#include <cstdint>
#include "duckdb.hpp"
#include "duckdb/hyleon/functions/ai/ai_image_arguments.hpp"
#include "duckdb/hyleon/functions/ai/ai_internal.hpp"
#include "duckdb/hyleon/functions/ai/ai_options.hpp"
#include "duckdb/hyleon/functions/ai/ai_provider_config_cache.hpp"
#include "duckdb/hyleon/operators/ai/ai_optimizer_extension.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"
#include "duckdb/hyleon/functions/ai/ai_provider_secrets.hpp"
#include "duckdb/hyleon/storage/lance/sql/secrets.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/string_util.hpp"
using namespace ::duckdb::hyleon::storage::lance::sql;

namespace duckdb::hyleon::functions::ai {

namespace {

bool TryNonEmptyValue(const Value& value, string& out) {
  if (value.IsNull()) {
    return false;
  }
  out = value.ToString();
  return !out.empty();
}

bool IsChatCompletionsAPIType(const string& api_type) {
  return ::hyleon::common::text::EqualFold(api_type, "chat") ||
         ::hyleon::common::text::EqualFold(api_type, "openai_chat") ||
         ::hyleon::common::text::EqualFold(api_type, "chat_completions");
}

bool TrySecretValue(const KeyValueSecret* secret, const string& key, string& out) {
  if (secret == nullptr) {
    return false;
  }
  return TryNonEmptyValue(secret->TryGetValue(Identifier(key)), out);
}

}

ParsedAIRequestOptions ParseAIRequestOptions(const string& options) {
  ParsedAIRequestOptions parsed;
  if (options.empty()) {
    return parsed;
  }
  (void)ReadAIRequestOptionsDocument(options);
  parsed.document = options;
  return parsed;
}

AIProviderConfig ResolveAIProviderConfig(ClientContext& context) {
  AIProviderConfig config;
  const auto provider = GetAISecret(context);

  const auto secret_entry = LookupKeyValueSecret(context, provider, kAiProviderSecretType);
  const auto* secret = AsKeyValueSecret(secret_entry.get());

  string api_type = "openai";
  if (secret != nullptr && !TrySecretValue(secret, kAiProviderSecretApiType, api_type)) {
    throw InvalidInputException(
        "ai_provider secret '%s' requires api_type; use 'openai' for the Responses API or 'chat' "
        "for chat/completions",
        provider);
  }
  config.chat_completions = IsChatCompletionsAPIType(api_type);
  if (!config.chat_completions && !::hyleon::common::text::EqualFold(api_type, "openai")) {
    throw NotImplementedException("ai_provider api_type '%s' is not implemented", api_type);
  }

  config.model = GetAIModel(context);
  if (config.model.empty()) {
    TrySecretValue(secret, kAiProviderSecretDefaultModel, config.model);
  }

  TrySecretValue(secret, kAiProviderSecretBaseUrl, config.base_url);
  TrySecretValue(secret, kAiProviderSecretApiKey, config.api_key);
  TrySecretValue(secret, kAiProviderSecretChatPath, config.chat_path);
  if (!config.chat_path.empty() && config.chat_path.front() != '/') {
    throw InvalidInputException("ai_provider secret chat_path '%s' must start with '/'",
                                config.chat_path);
  }
  config.request_options = GetAIRequestOptions(context);
  if (config.request_options.empty()) {
    TrySecretValue(secret, kAiProviderSecretRequestOptions, config.request_options);
  }
  config.parsed_request_options = ParseAIRequestOptions(config.request_options);
  config.http_timeout_s = GetAIHTTPTimeoutSeconds(context);
  config.connect_timeout_s = GetAIConnectTimeoutSeconds(context);
  config.total_timeout_s = GetAITotalTimeoutSeconds(context);
  config.max_concurrency = GetAIMaxConcurrency(context);
  config.retries = GetAIRetries(context);
  config.retry_backoff_ms = GetAIRetryBackoffMs(context);
  config.max_images_per_call = GetAIMaxImagesPerCall(context);

  config.base_url = ::hyleon::common::text::TrimTrailingSlashes(config.base_url);
  if (config.model.empty()) {
    throw InvalidInputException(
        "AI functions require a model; set ai_model or create an ai_provider secret with "
        "default_model");
  }
  if (config.base_url.empty()) {
    throw InvalidInputException("AI functions require an ai_provider secret base_url");
  }
  return config;
}

shared_ptr<const AIProviderConfig> GetAIProviderConfig(ClientContext& context) {
  auto& cache = GetAIProviderConfigCache(context);
  bool hit = false;
  auto cached = cache.Get(hit);
  if (hit) {
    return cached;
  }
  auto resolved = make_shared_ptr<const AIProviderConfig>(ResolveAIProviderConfig(context));
  cache.Store(resolved);
  return resolved;
}

void InvalidateAIConfig(ClientContext& context) {
  GetAIProviderConfigCache(context).Invalidate();
}

uint64_t AIConfigResolutionCount(ClientContext& context) {
  return GetAIProviderConfigCache(context).Resolutions();
}

}  // namespace duckdb::hyleon::functions::ai
