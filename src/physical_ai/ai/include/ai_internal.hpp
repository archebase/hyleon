#pragma once

#include "ai_options.hpp"

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "json_reader.hpp"
#include "pgwire/ascii_case.hpp"

namespace duckdb {

static constexpr const char* AI_FUNC_EVAL = "ai_eval";
static constexpr const char* AI_FUNC_EVAL_JSON = "ai_eval_json";
static constexpr const char* AI_FUNC_PRED = "ai_pred";
static constexpr const char* AI_FUNC_EVAL_WITH_IMG = "ai_eval_with_img";
static constexpr const char* AI_FUNC_EVAL_JSON_WITH_IMG = "ai_eval_json_with_img";
static constexpr const char* AI_FUNC_PRED_WITH_IMG = "ai_pred_with_img";
static constexpr const char* AI_FUNC_REFRESH_CONFIG = "ai_refresh_config";
static constexpr const char* DEFAULT_AI_PROVIDER = "openai";
static constexpr const char* AI_EXTENSION_NAME = "ai";
static constexpr const char* AI_PROVIDER_SECRET_TYPE = "ai_provider";
static constexpr const char* AI_PROVIDER_SECRET_CONFIG = "config";
static constexpr const char* AI_PROVIDER_SECRET_API_TYPE = "api_type";
static constexpr const char* AI_PROVIDER_SECRET_BASE_URL = "base_url";
static constexpr const char* AI_PROVIDER_SECRET_API_KEY = "api_key";
static constexpr const char* AI_PROVIDER_SECRET_DEFAULT_MODEL = "default_model";
static constexpr const char* AI_PROVIDER_SECRET_CHAT_PATH = "chat_path";
static constexpr const char* AI_PROVIDER_SECRET_REQUEST_OPTIONS = "request_options";

inline bool IsAIFunctionName(const string& name) {
  return hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_PRED) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_WITH_IMG) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON_WITH_IMG) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_PRED_WITH_IMG);
}

inline bool IsAIEvalName(const string& name) {
  return hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_WITH_IMG) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON_WITH_IMG);
}

inline bool IsAIEvalJSONName(const string& name) {
  return hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON_WITH_IMG);
}

inline bool IsAIWithImgName(const string& name) {
  return hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_WITH_IMG) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_EVAL_JSON_WITH_IMG) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_PRED_WITH_IMG);
}

inline bool IsAIPredName(const string& name) {
  return hyleon::pgwire::EqualFold(name, AI_FUNC_PRED) ||
         hyleon::pgwire::EqualFold(name, AI_FUNC_PRED_WITH_IMG);
}

struct ParsedAIRequestOptions {
  string document;
};

physical_ai::JSONDocument ReadAIRequestOptionsDocument(const string& options);

struct AIProviderConfig {
  string base_url;
  string api_key;
  string model;
  idx_t http_timeout_s = DEFAULT_AI_HTTP_TIMEOUT_SECONDS;
  idx_t connect_timeout_s = DEFAULT_AI_CONNECT_TIMEOUT_SECONDS;
  idx_t total_timeout_s = DEFAULT_AI_TOTAL_TIMEOUT_SECONDS;
  bool chat_completions = false;
  string chat_path;
  string request_options;
  ParsedAIRequestOptions parsed_request_options;
  idx_t max_concurrency = DEFAULT_AI_MAX_CONCURRENCY;
  idx_t retries = DEFAULT_AI_RETRIES;
  idx_t retry_backoff_ms = DEFAULT_AI_RETRY_BACKOFF_MS;
  idx_t max_images_per_call = DEFAULT_AI_MAX_IMAGES_PER_CALL;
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
