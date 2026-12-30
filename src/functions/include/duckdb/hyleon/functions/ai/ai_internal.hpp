#pragma once

#include "duckdb/hyleon/functions/ai/ai_options.hpp"

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/text/ascii_case.hpp"
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::ai {

static constexpr const char* kAiFuncEval = "ai_eval";
static constexpr const char* kAiFuncEvalJson = "ai_eval_json";
static constexpr const char* kAiFuncPred = "ai_pred";
static constexpr const char* kAiFuncEvalWithImg = "ai_eval_with_img";
static constexpr const char* kAiFuncEvalJsonWithImg = "ai_eval_json_with_img";
static constexpr const char* kAiFuncPredWithImg = "ai_pred_with_img";
static constexpr const char* kAiFuncRefreshConfig = "ai_refresh_config";
static constexpr const char* kDefaultAiProvider = "openai";
static constexpr const char* kAiExtensionName = "ai";
static constexpr const char* kAiProviderSecretType = "ai_provider";
static constexpr const char* kAiProviderSecretConfig = "config";
static constexpr const char* kAiProviderSecretApiType = "api_type";
static constexpr const char* kAiProviderSecretBaseUrl = "base_url";
static constexpr const char* kAiProviderSecretApiKey = "api_key";
static constexpr const char* kAiProviderSecretDefaultModel = "default_model";
static constexpr const char* kAiProviderSecretChatPath = "chat_path";
static constexpr const char* kAiProviderSecretRequestOptions = "request_options";

inline bool IsAIFunctionName(const string& name) {
  return ::hyleon::common::text::EqualFold(name, kAiFuncEval) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalJson) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncPred) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalWithImg) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalJsonWithImg) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncPredWithImg);
}

inline bool IsAIEvalName(const string& name) {
  return ::hyleon::common::text::EqualFold(name, kAiFuncEval) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalJson) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalWithImg) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalJsonWithImg);
}

inline bool IsAIEvalJSONName(const string& name) {
  return ::hyleon::common::text::EqualFold(name, kAiFuncEvalJson) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalJsonWithImg);
}

inline bool IsAIWithImgName(const string& name) {
  return ::hyleon::common::text::EqualFold(name, kAiFuncEvalWithImg) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncEvalJsonWithImg) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncPredWithImg);
}

inline bool IsAIPredName(const string& name) {
  return ::hyleon::common::text::EqualFold(name, kAiFuncPred) ||
         ::hyleon::common::text::EqualFold(name, kAiFuncPredWithImg);
}

struct ParsedAIRequestOptions {
  string document;
};

::hyleon::common::json::JSONDocument ReadAIRequestOptionsDocument(const string& options);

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

enum class AIResultKind : uint8_t { TEXT, JSON, BOOL };

AIProviderConfig ResolveAIProviderConfig(ClientContext& context);

shared_ptr<const AIProviderConfig> GetAIProviderConfig(ClientContext& context);

void InvalidateAIConfig(ClientContext& context);

void InvalidateAIConfig(ClientContext& context, SetScope scope, Value& parameter);

uint64_t AIConfigResolutionCount(ClientContext& context);

ParsedAIRequestOptions ParseAIRequestOptions(const string& options);

string RenderAIPrompt(const string& prompt_template, const vector<string>& arguments);

string ExecuteAIEval(ClientContext& context, const AIProviderConfig& config, AIResultKind kind,
                     const string& schema, const string& prompt,
                     const vector<ImagePayload>& images = {}, const string& system_prompt = "");

bool ExecuteAIPred(ClientContext& context, const AIProviderConfig& config, const string& prompt,
                   const vector<ImagePayload>& images = {}, const string& system_prompt = "");

vector<string> ExecuteAIEvalBatch(ClientContext& context, const AIProviderConfig& config,
                                  const vector<string>& prompts, const string& schema,
                                  const string& system_prompt = "");

vector<bool> ExecuteAIPredBatch(ClientContext& context, const AIProviderConfig& config,
                                const vector<string>& prompts, const string& system_prompt = "");

}
