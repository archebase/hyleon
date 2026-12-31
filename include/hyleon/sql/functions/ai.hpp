#pragma once

#include <cstdint>
#include <string>

#include "duckdb.hpp"
#include "hyleon/sql/functions/ai_options.hpp"

namespace hyleon::sql {

using duckdb::idx_t;
using std::string;

inline constexpr const char* kAiExtensionName = "ai";

struct ParsedAIRequestOptions {
  string document;
};

struct AIProviderConfig {
  string base_url;
  string api_key;
  string model;
  idx_t http_timeout_s = kDefaultAiHttpTimeoutSeconds;
  idx_t connect_timeout_s = kDefaultAiConnectTimeoutSeconds;
  idx_t total_timeout_s = kDefaultAiTotalTimeoutSeconds;
  bool chat_completions = false;
  string chat_path;
  string request_options;
  ParsedAIRequestOptions parsed_request_options;
  idx_t max_concurrency = kDefaultAiMaxConcurrency;
  idx_t retries = kDefaultAiRetries;
  idx_t retry_backoff_ms = kDefaultAiRetryBackoffMs;
  idx_t max_images_per_call = kDefaultAiMaxImagesPerCall;
};

struct ImagePayload {
  string mime_type;
  string data;
};

}
