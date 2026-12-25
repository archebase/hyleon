#pragma once

#include <array>

#include "duckdb.hpp"
#include "session_option.hpp"

namespace duckdb {

static constexpr const char* AI_OPTION_SECRET = "ai_secret";
static constexpr const char* AI_OPTION_MODEL = "ai_model";
static constexpr const char* AI_OPTION_MAX_IMAGES_PER_CALL = "ai_max_images_per_call";
static constexpr idx_t DEFAULT_AI_MAX_IMAGES_PER_CALL = 64;
static constexpr idx_t MAX_AI_MAX_IMAGES_PER_CALL = 1024;
static constexpr const char* AI_OPTION_HTTP_TIMEOUT_SECONDS = "ai_http_timeout_s";
static constexpr idx_t MAX_AI_HTTP_TIMEOUT_SECONDS = 86400;
static constexpr const char* AI_OPTION_CONNECT_TIMEOUT_SECONDS = "ai_connect_timeout_s";
static constexpr idx_t DEFAULT_AI_CONNECT_TIMEOUT_SECONDS = 30;
static constexpr idx_t MAX_AI_CONNECT_TIMEOUT_SECONDS = 86400;
static constexpr const char* AI_OPTION_TOTAL_TIMEOUT_SECONDS = "ai_total_timeout_s";
static constexpr idx_t DEFAULT_AI_TOTAL_TIMEOUT_SECONDS = 900;
static constexpr idx_t MAX_AI_TOTAL_TIMEOUT_SECONDS = 86400;
static constexpr idx_t MIN_AI_TOTAL_TIMEOUT_SECONDS = 1;
static constexpr const char* AI_OPTION_REQUEST_OPTIONS = "ai_request_options";
static constexpr const char* AI_OPTION_MAX_CONCURRENCY = "ai_max_concurrency";
static constexpr idx_t DEFAULT_AI_MAX_CONCURRENCY = 0;
static constexpr idx_t MAX_AI_MAX_CONCURRENCY = 1024;
static constexpr const char* AI_OPTION_RETRIES = "ai_retries";
static constexpr idx_t DEFAULT_AI_RETRIES = 0;
static constexpr idx_t MAX_AI_RETRIES = 10;
static constexpr const char* AI_OPTION_RETRY_BACKOFF_MS = "ai_retry_backoff_ms";
static constexpr idx_t DEFAULT_AI_RETRY_BACKOFF_MS = 250;
static constexpr idx_t MAX_AI_RETRY_BACKOFF_MS = 30000;
static constexpr idx_t DEFAULT_AI_HTTP_TIMEOUT_SECONDS = 600;

inline const std::array<physical_ai::SessionOptionSpec, 10>& AI_OPTIONS() {
  static const std::array<physical_ai::SessionOptionSpec, 10> spec = {{
      {AI_OPTION_SECRET, LogicalTypeId::VARCHAR, "AI secret name for AI model calls",
       Value("openai"), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {AI_OPTION_MODEL, LogicalTypeId::VARCHAR, "Default model name for AI model calls", Value(""),
       0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {AI_OPTION_MAX_IMAGES_PER_CALL, LogicalTypeId::UBIGINT,
       "Maximum number of images accepted by one AI model call",
       Value::UBIGINT(DEFAULT_AI_MAX_IMAGES_PER_CALL), 1, MAX_AI_MAX_IMAGES_PER_CALL},
      {AI_OPTION_HTTP_TIMEOUT_SECONDS, LogicalTypeId::UBIGINT,
       "Read and write timeout in seconds for one AI provider HTTP request",
       Value::UBIGINT(DEFAULT_AI_HTTP_TIMEOUT_SECONDS), 1, MAX_AI_HTTP_TIMEOUT_SECONDS},
      {AI_OPTION_CONNECT_TIMEOUT_SECONDS, LogicalTypeId::UBIGINT,
       "Connect timeout in seconds for one AI provider HTTP request",
       Value::UBIGINT(DEFAULT_AI_CONNECT_TIMEOUT_SECONDS), 1, MAX_AI_CONNECT_TIMEOUT_SECONDS},
      {AI_OPTION_TOTAL_TIMEOUT_SECONDS, LogicalTypeId::UBIGINT,
       "Wall-clock ceiling in seconds for one ai_* call including every retry and its backoff",
       Value::UBIGINT(DEFAULT_AI_TOTAL_TIMEOUT_SECONDS), MIN_AI_TOTAL_TIMEOUT_SECONDS,
       MAX_AI_TOTAL_TIMEOUT_SECONDS},
      {AI_OPTION_REQUEST_OPTIONS, LogicalTypeId::VARCHAR,
       "JSON object merged into every AI provider request body, overriding the top-level fields "
       "the "
       "request builder wrote",
       Value(""), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {AI_OPTION_MAX_CONCURRENCY, LogicalTypeId::UBIGINT,
       "Most AI requests one provider receives at the same time (0 = no cap)",
       Value::UBIGINT(DEFAULT_AI_MAX_CONCURRENCY), 0, MAX_AI_MAX_CONCURRENCY},
      {AI_OPTION_RETRIES, LogicalTypeId::UBIGINT,
       "Retries for a rate limit, timeout or provider failure (0 = one attempt)",
       Value::UBIGINT(DEFAULT_AI_RETRIES), 0, MAX_AI_RETRIES},
      {AI_OPTION_RETRY_BACKOFF_MS, LogicalTypeId::UBIGINT,
       "First retry delay in milliseconds; it doubles per attempt",
       Value::UBIGINT(DEFAULT_AI_RETRY_BACKOFF_MS), 0, MAX_AI_RETRY_BACKOFF_MS},
  }};
  ;
  return spec;
}

void RegisterAIOptions(DatabaseInstance& instance, set_option_callback_t on_set = nullptr);

string GetAISecret(ClientContext& context);

string GetAIModel(ClientContext& context);

string GetAIRequestOptions(ClientContext& context);

idx_t GetAIMaxImagesPerCall(ClientContext& context);

idx_t GetAIHTTPTimeoutSeconds(ClientContext& context);

idx_t GetAIConnectTimeoutSeconds(ClientContext& context);

idx_t GetAITotalTimeoutSeconds(ClientContext& context);

idx_t GetAIMaxConcurrency(ClientContext& context);

idx_t GetAIRetries(ClientContext& context);

idx_t GetAIRetryBackoffMs(ClientContext& context);

inline void ReadAIProviderNames(ClientContext& context, string& out_secret, string& out_model) {
  out_secret = physical_ai::ReadOptionText(context, AI_OPTIONS(), AI_OPTION_SECRET);
  out_model = physical_ai::ReadOptionText(context, AI_OPTIONS(), AI_OPTION_MODEL);
}

bool IsAIOptionsType(const LogicalType& type);

string ReadAISystemPrompt(const Value& options);

}
