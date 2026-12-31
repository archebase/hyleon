#pragma once

#include <array>

#include "duckdb.hpp"
#include "hyleon/extension/session_option.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::DatabaseInstance;
using duckdb::idx_t;
using duckdb::LogicalType;
using duckdb::LogicalTypeId;
using duckdb::set_option_callback_t;
using duckdb::Value;
using std::string;

static constexpr const char* kAiOptionSecret = "ai_secret";
static constexpr const char* kAiOptionModel = "ai_model";
static constexpr const char* kAiOptionMaxImagesPerCall = "ai_max_images_per_call";
static constexpr idx_t kDefaultAiMaxImagesPerCall = 64;
static constexpr idx_t kMaxAiMaxImagesPerCall = 1024;
static constexpr const char* kAiOptionHttpTimeoutSeconds = "ai_http_timeout_s";
static constexpr idx_t kMaxAiHttpTimeoutSeconds = 86400;
static constexpr const char* kAiOptionConnectTimeoutSeconds = "ai_connect_timeout_s";
static constexpr idx_t kDefaultAiConnectTimeoutSeconds = 30;
static constexpr idx_t kMaxAiConnectTimeoutSeconds = 86400;
static constexpr const char* kAiOptionTotalTimeoutSeconds = "ai_total_timeout_s";
static constexpr idx_t kDefaultAiTotalTimeoutSeconds = 900;
static constexpr idx_t kMaxAiTotalTimeoutSeconds = 86400;
static constexpr idx_t kMinAiTotalTimeoutSeconds = 1;
static constexpr const char* kAiOptionRequestOptions = "ai_request_options";
static constexpr const char* kAiOptionMaxConcurrency = "ai_max_concurrency";
static constexpr idx_t kDefaultAiMaxConcurrency = 0;
static constexpr idx_t kMaxAiMaxConcurrency = 1024;
static constexpr const char* kAiOptionRetries = "ai_retries";
static constexpr idx_t kDefaultAiRetries = 0;
static constexpr idx_t kMaxAiRetries = 10;
static constexpr const char* kAiOptionRetryBackoffMs = "ai_retry_backoff_ms";
static constexpr idx_t kDefaultAiRetryBackoffMs = 250;
static constexpr idx_t kMaxAiRetryBackoffMs = 30000;
static constexpr idx_t kDefaultAiHttpTimeoutSeconds = 600;

inline const std::array<hyleon::extension::SessionOptionSpec, 10>& AI_OPTIONS() {
  static const std::array<hyleon::extension::SessionOptionSpec, 10> spec = {{
      {kAiOptionSecret, LogicalTypeId::VARCHAR, "AI secret name for AI model calls",
       Value("openai"), 0, hyleon::extension::kSessionOptionUnbounded},
      {kAiOptionModel, LogicalTypeId::VARCHAR, "Default model name for AI model calls", Value(""),
       0, hyleon::extension::kSessionOptionUnbounded},
      {kAiOptionMaxImagesPerCall, LogicalTypeId::UBIGINT,
       "Maximum number of images accepted by one AI model call",
       Value::UBIGINT(kDefaultAiMaxImagesPerCall), 1, kMaxAiMaxImagesPerCall},
      {kAiOptionHttpTimeoutSeconds, LogicalTypeId::UBIGINT,
       "Read and write timeout in seconds for one AI provider HTTP request",
       Value::UBIGINT(kDefaultAiHttpTimeoutSeconds), 1, kMaxAiHttpTimeoutSeconds},
      {kAiOptionConnectTimeoutSeconds, LogicalTypeId::UBIGINT,
       "Connect timeout in seconds for one AI provider HTTP request",
       Value::UBIGINT(kDefaultAiConnectTimeoutSeconds), 1, kMaxAiConnectTimeoutSeconds},
      {kAiOptionTotalTimeoutSeconds, LogicalTypeId::UBIGINT,
       "Wall-clock ceiling in seconds for one ai_* call including every retry and its backoff",
       Value::UBIGINT(kDefaultAiTotalTimeoutSeconds), kMinAiTotalTimeoutSeconds,
       kMaxAiTotalTimeoutSeconds},
      {kAiOptionRequestOptions, LogicalTypeId::VARCHAR,
       "JSON object merged into every AI provider request body, overriding the top-level fields "
       "the "
       "request builder wrote",
       Value(""), 0, hyleon::extension::kSessionOptionUnbounded},
      {kAiOptionMaxConcurrency, LogicalTypeId::UBIGINT,
       "Most AI requests one provider receives at the same time (0 = no cap)",
       Value::UBIGINT(kDefaultAiMaxConcurrency), 0, kMaxAiMaxConcurrency},
      {kAiOptionRetries, LogicalTypeId::UBIGINT,
       "Retries for a rate limit, timeout or provider failure (0 = one attempt)",
       Value::UBIGINT(kDefaultAiRetries), 0, kMaxAiRetries},
      {kAiOptionRetryBackoffMs, LogicalTypeId::UBIGINT,
       "First retry delay in milliseconds; it doubles per attempt",
       Value::UBIGINT(kDefaultAiRetryBackoffMs), 0, kMaxAiRetryBackoffMs},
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
  out_secret = hyleon::extension::ReadOptionText(context, AI_OPTIONS(), kAiOptionSecret);
  out_model = hyleon::extension::ReadOptionText(context, AI_OPTIONS(), kAiOptionModel);
}

bool IsAIOptionsType(const LogicalType& type);

string ReadAISystemPrompt(const Value& options);

}
