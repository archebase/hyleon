#include "duckdb/hyleon/functions/ai/ai_internal.hpp"

#include "duckdb/hyleon/functions/ai/ai_options.hpp"
#include "duckdb/hyleon/functions/ai/ai_provider_gate.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/client_context.hpp"
#include "httplib.hpp"
#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/common/text/identifier_char.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/common/text/whitespace.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::ai {

namespace {

struct OpenAIChatRequest {
  string prompt;
  string schema;
  vector<ImagePayload> images;
  bool batch = false;
  bool json_response = false;
  string system_prompt;
};

::hyleon::common::json::JSONDocument ParseJSONResponse(const string& text,
                                                       duckdb_yyjson::yyjson_read_flag flags,
                                                       const char* what) {
  duckdb_yyjson::yyjson_read_err error{};
  auto doc = ::hyleon::common::json::JSONDocument::Parse(text, flags, error);
  if (!doc) {
    throw InvalidInputException("%s is not valid JSON: %s; got: %s", what,
                                ::hyleon::common::json::FormatJSONError(error),
                                ::hyleon::common::text::BoundedTextPreview(text));
  }
  return doc;
}

bool TryReadJSONBoolField(duckdb_yyjson::yyjson_val* object, const char* key, bool& result) {
  auto* value = ::hyleon::common::json::JSONField(object, key);
  if (value == nullptr) {
    return false;
  }
  if (!duckdb_yyjson::yyjson_is_bool(value)) {
    throw InvalidInputException("AI provider response field '%s' must be a JSON boolean", key);
  }
  result = duckdb_yyjson::yyjson_get_bool(value);
  return true;
}

duckdb_yyjson::yyjson_val* GetJSONArrayField(duckdb_yyjson::yyjson_val* object, const char* key) {
  auto* value = ::hyleon::common::json::JSONField(object, key);
  return ::hyleon::common::json::JSONIsArray(value) ? value : nullptr;
}

string WriteJSONValue(duckdb_yyjson::yyjson_val* value) {
  const ::hyleon::common::json::JSONWriteArena arena;
  auto written = arena.Write(value, 0);
  if (!written.has_value()) {
    throw InvalidInputException("Failed to read the AI provider response JSON value");
  }
  return std::move(*written);
}

string MergeRequestOptions(const string& body, const ParsedAIRequestOptions& options) {
  if (options.document.empty()) {
    return body;
  }
  const auto body_doc = ParseJSONResponse(body, 0, "the AI request body");
  const auto options_doc = ReadAIRequestOptionsDocument(options.document);
  auto* merged_doc = duckdb_yyjson::yyjson_mut_doc_new(nullptr);
  if (merged_doc == nullptr) {
    throw InternalException("cannot allocate the AI request body document");
  }
  auto* root = duckdb_yyjson::yyjson_val_mut_copy(merged_doc, body_doc.Root());
  duckdb_yyjson::yyjson_mut_doc_set_root(merged_doc, root);
  auto* options_root = options_doc.Root();
  bool every_option_merged = true;
  ::hyleon::common::json::ForEachJSONObjectField(
      options_root, [&](std::string_view key, duckdb_yyjson::yyjson_val* value) {
        if (!every_option_merged) {
          return;
        }
        auto* copied_key = duckdb_yyjson::yyjson_mut_strncpy(merged_doc, key.data(), key.size());
        auto* copied_value = duckdb_yyjson::yyjson_val_mut_copy(merged_doc, value);
        every_option_merged = copied_key != nullptr && copied_value != nullptr &&
                              duckdb_yyjson::yyjson_mut_obj_put(root, copied_key, copied_value);
      });
  if (!every_option_merged) {
    duckdb_yyjson::yyjson_mut_doc_free(merged_doc);
    throw InternalException("cannot merge ai_request_options into the AI request body");
  }
  const ::hyleon::common::json::JSONWriteArena arena;
  auto written = arena.Write(merged_doc, 0);
  duckdb_yyjson::yyjson_mut_doc_free(merged_doc);
  if (!written.has_value()) {
    throw InternalException("cannot serialize the AI request body");
  }
  return std::move(*written);
}

string NormalizeJSONOutput(string content) {
  content = ::hyleon::common::text::TrimSpaceCopy(std::move(content));
  duckdb_yyjson::yyjson_read_err error;
  const auto doc = ::hyleon::common::json::JSONDocument::Parse(
      content,
      duckdb_yyjson::YYJSON_READ_ALLOW_INF_AND_NAN |
          duckdb_yyjson::YYJSON_READ_ALLOW_TRAILING_COMMAS |
          duckdb_yyjson::YYJSON_READ_BIGNUM_AS_RAW,
      error);
  if (!doc) {
    throw InvalidInputException("LLM response for ai_eval_json must be valid JSON; got: %s",
                                ::hyleon::common::text::BoundedTextPreview(content));
  }
  const ::hyleon::common::json::JSONWriteArena arena;
  auto normalized = arena.Write(doc.Root(), duckdb_yyjson::YYJSON_WRITE_ALLOW_INF_AND_NAN);
  if (!normalized.has_value()) {
    throw InvalidInputException("Failed to normalize LLM JSON response");
  }
  return std::move(*normalized);
}

::hyleon::common::text::UriParts DecomposeProviderURL(const string& url) {
  return ::hyleon::common::text::UriHttpEndpoint("ai_provider base_url", url);
}

vector<string> ExtractIndexedResultsArray(const string& body, bool text_output) {
  auto doc = ParseJSONResponse(
      body, duckdb_yyjson::YYJSON_READ_ALLOW_INF_AND_NAN | duckdb_yyjson::YYJSON_READ_BIGNUM_AS_RAW,
      "the provider answer");
  auto* items = GetJSONArrayField(doc.Root(), "results");
  if (items == nullptr) {
    throw InvalidInputException(
        "LLM batch response does not contain a JSON array field named 'results': %s",
        ::hyleon::common::text::BoundedTextPreview(body));
  }
  const auto item_count = duckdb_yyjson::yyjson_arr_size(items);
  vector<string> results(item_count);
  vector<bool> seen(item_count, false);
  ::hyleon::common::json::ForEachJSONArrayItem(items, [&](duckdb_yyjson::yyjson_val* item) {
    auto* index_val = ::hyleon::common::json::JSONField(item, "index");
    auto* result_val = ::hyleon::common::json::JSONField(item, "result");
    if (index_val == nullptr || result_val == nullptr || !duckdb_yyjson::yyjson_is_int(index_val)) {
      throw InvalidInputException(
          "LLM batch response item must be an object with an integer field 'index' and a field "
          "'result', got: %s",
          ::hyleon::common::text::BoundedTextPreview(WriteJSONValue(item)));
    }
    const std::optional<int64_t> index = ::hyleon::common::json::TryReadJSONInt64(index_val);
    if (!index.has_value()) {
      throw InvalidInputException(
          "LLM batch response item index is out of range for %llu inputs: %s", item_count,
          ::hyleon::common::text::BoundedTextPreview(WriteJSONValue(item)));
    }
    if (*index < 0 || static_cast<uint64_t>(*index) >= item_count) {
      throw InvalidInputException(
          "LLM batch response item index %lld is out of range for %llu inputs", *index, item_count);
    }
    const auto position = static_cast<size_t>(*index);
    if (seen[position]) {
      throw InvalidInputException("LLM batch response returned duplicate index %lld", *index);
    }
    if (text_output && !duckdb_yyjson::yyjson_is_str(result_val)) {
      throw InvalidInputException(
          "LLM batch response for ai_eval must contain a JSON string result, got: %s",
          ::hyleon::common::text::BoundedTextPreview(WriteJSONValue(item)));
    }
    if (text_output) {
      results[position] = ::hyleon::common::json::TryReadJSONString(result_val).value_or(string());
    } else {
      results[position] = WriteJSONValue(result_val);
    }
    seen[position] = true;
  });
  for (idx_t i = 0; i < seen.size(); i++) {
    if (!seen[i]) {
      throw InvalidInputException("LLM batch response is missing a result for index %llu", i);
    }
  }
  return results;
}

bool ParseAIPredResponse(string content) {
  content = ::hyleon::common::text::TrimSpaceCopy(std::move(content));
  bool result = false;
  if (const auto parsed = ::hyleon::common::text::ParseBoolTextOption(content);
      parsed.has_value()) {
    return *parsed;
  }
  auto doc = ParseJSONResponse(content, duckdb_yyjson::YYJSON_READ_ALLOW_INF_AND_NAN,
                               "the boolean answer");
  auto* root = doc.Root();
  if (root != nullptr && duckdb_yyjson::yyjson_is_bool(root)) {
    return duckdb_yyjson::yyjson_get_bool(root);
  }
  if (root != nullptr) {
    string text;
    if (::hyleon::common::json::TryReadJSONStringField(root, "answer", text)) {
      if (const auto parsed = ::hyleon::common::text::ParseBoolTextOption(text);
          parsed.has_value()) {
        return *parsed;
      }
    }
  }
  if (TryReadJSONBoolField(root, "answer", result)) {
    return result;
  }
  throw InvalidInputException(
      "LLM response for ai_pred must be a boolean, yes/no, or JSON object with boolean field "
      "'answer'; got: %s",
      ::hyleon::common::text::BoundedTextPreview(content));
}

string BuildResponseFormat(const string& schema, bool batch) {
  string response_schema;
  if (batch) {
    auto item_schema = schema.empty() ? R"({"type":"string"})" : schema;
    response_schema =
        "{\"type\":\"object\",\"properties\":{\"results\":{\"type\":\"array\","
        "\"items\":{\"type\":\"object\",\"properties\":{\"index\":{\"type\":"
        "\"integer\"},\"result\":" +
        item_schema +
        "},\"required\":[\"index\",\"result\"],\"additionalProperties\":false}}},"
        "\"required\":[\"results\"],\"additionalProperties\":false}";
  } else if (schema.empty()) {
    return "";
  } else {
    response_schema = schema;
  }
  return ",\"text\":{\"format\":{\"type\":\"json_schema\",\"name\":\"ai_eval_json\","
         "\"strict\":true,\"schema\":" +
         response_schema + "}}";
}

string AIPredSchema() {
  return "{\"type\":\"object\",\"properties\":{\"answer\":{\"type\":\"boolean\"}},"
         "\"required\":[\"answer\"],\"additionalProperties\":false}";
}

string BuildAIPredPrompt(const string& prompt) {
  return "Evaluate the following predicate. Return only a JSON object with exactly one boolean "
         "field named \"answer\", for example {\"answer\":true} or {\"answer\":false}. Do not "
         "return markdown or explanatory text.\n\nPredicate:\n" +
         prompt;
}

string BuildStructuredJSONPrompt(const string& schema, const string& prompt) {
  return "Return only a JSON value that conforms to this JSON schema. Do not return markdown or "
         "explanatory text.\n\nSchema:\n" +
         schema + "\n\nPrompt:\n" + prompt;
}

string BuildOpenAIResponsesBody(const AIProviderConfig& config, const OpenAIChatRequest& request) {
  string content = R"([{"type":"input_text","text":")" +
                   ::hyleon::common::json::JsonEscape(request.prompt) + "\"}";
  for (const auto& image : request.images) {
    content += R"(,{"type":"input_image","image_url":"data:)" +
               ::hyleon::common::json::JsonEscape(image.mime_type) + ";base64," +
               ::hyleon::common::json::JsonEscape(Blob::ToBase64(string_t(image.data))) + "\"}";
  }
  content += "]";
  const auto system = request.system_prompt.empty()
                          ? string()
                          : R"({"role":"system","content":[{"type":"input_text","text":")" +
                                ::hyleon::common::json::JsonEscape(request.system_prompt) +
                                "\"}]},";
  auto body = R"({"model":")" + ::hyleon::common::json::JsonEscape(config.model) +
              R"(","stream":true,"input":[)" + system + R"({"role":"user","content":)" + content +
              "}]" + BuildResponseFormat(request.schema, request.batch) + "}";
  return MergeRequestOptions(body, config.parsed_request_options);
}

string BuildChatCompletionsBody(const AIProviderConfig& config, const OpenAIChatRequest& request) {
  string content =
      R"([{"type":"text","text":")" + ::hyleon::common::json::JsonEscape(request.prompt) + "\"}";
  for (const auto& image : request.images) {
    content += R"(,{"type":"image_url","image_url":{"url":"data:)" +
               ::hyleon::common::json::JsonEscape(image.mime_type) + ";base64," +
               ::hyleon::common::json::JsonEscape(Blob::ToBase64(string_t(image.data))) + "\"}}";
  }
  content += "]";
  const auto system = request.system_prompt.empty()
                          ? string()
                          : R"({"role":"system","content":")" +
                                ::hyleon::common::json::JsonEscape(request.system_prompt) + "\"},";
  auto body = R"({"model":")" + ::hyleon::common::json::JsonEscape(config.model) +
              R"(","messages":[)" + system + R"({"role":"user","content":)" + content + "}]";
  if (request.json_response) {
    body += R"(,"response_format":{"type":"json_object"})";
  }
  body += "}";
  return MergeRequestOptions(body, config.parsed_request_options);
}

string ExtractResponsesOutputText(const string& body) {
  constexpr const char* data_prefix = "data:";
  constexpr const char* done_event = "response.output_text.done";
  bool found = false;
  string malformed;
  string result;
  for (const auto& raw_line : StringUtil::Split(body, '\n')) {
    const auto line = ::hyleon::common::text::TrimSpaceCopy(raw_line);
    if (!StringUtil::StartsWith(line, data_prefix)) {
      continue;
    }
    const auto payload = ::hyleon::common::text::TrimSpaceCopy(line.substr(strlen(data_prefix)));
    duckdb_yyjson::yyjson_read_err parse_error{};
    const auto doc = ::hyleon::common::json::JSONDocument::Parse(
        payload, duckdb_yyjson::YYJSON_READ_ALLOW_INF_AND_NAN, parse_error);
    if (!doc) {
      if (malformed.empty()) {
        malformed = ::hyleon::common::json::FormatJSONError(parse_error);
      }
      continue;
    }
    auto* root = doc.Root();
    string type;
    string text;
    if (::hyleon::common::json::TryReadJSONStringField(root, "type", type) && type == done_event &&
        ::hyleon::common::json::TryReadJSONStringField(root, "text", text)) {
      result = std::move(text);
      found = true;
    }
  }
  if (!found) {
    if (!malformed.empty()) {
      throw InvalidInputException(
          "OpenAI Responses stream does not contain completed output text: an event payload is not "
          "valid JSON: %s; got: %s",
          malformed, ::hyleon::common::text::BoundedTextPreview(body));
    }
    throw InvalidInputException(
        "OpenAI Responses stream does not contain completed output text: %s",
        ::hyleon::common::text::BoundedTextPreview(body));
  }
  return result;
}

string ChatCompletionsPath(const AIProviderConfig& config,
                           const ::hyleon::common::text::UriParts& url) {
  static constexpr const char* endpoint = "/chat/completions";
  if (!config.chat_path.empty()) {
    return url.remainder + config.chat_path;
  }
  if (StringUtil::EndsWith(config.base_url, endpoint)) {
    return url.remainder;
  }
  return url.remainder + endpoint;
}

string ExtractChatCompletionsText(const string& body) {
  const auto doc = ParseJSONResponse(body, 0, "OpenAI chat completions response");
  auto* choices = ::hyleon::common::json::JSONField(doc.Root(), "choices");
  auto* choice = ::hyleon::common::json::JSONIsArray(choices)
                     ? duckdb_yyjson::yyjson_arr_get_first(choices)
                     : nullptr;
  auto* message = ::hyleon::common::json::JSONField(choice, "message");
  const auto content = ::hyleon::common::json::TryReadJSONString(
      ::hyleon::common::json::JSONField(message, "content"));
  if (!content) {
    throw InvalidInputException(
        "OpenAI chat completions response has no choices[0].message.content: %s",
        ::hyleon::common::text::BoundedTextPreview(body));
  }
  return *content;
}

struct ProviderRequest {
  string origin;
  string path;
  string body;
};

using AIRequestClock = std::chrono::steady_clock;

constexpr std::chrono::milliseconds kAiCancelSleepSlice{50};

time_t RemainingMilliseconds(const AIRequestClock::time_point& deadline) {
  const auto now = AIRequestClock::now();
  if (now >= deadline) {
    return 0;
  }
  return static_cast<time_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

struct ProviderResponse {
  bool ok = false;
  int status = 0;
  bool transport_failure = false;
  string body;
  string error;
};

ProviderResponse PostOnce(const AIProviderConfig& config, const ProviderRequest& request,
                          time_t attempt_budget_ms, const ClientContext& context) {
  duckdb_httplib_openssl::Client client(request.origin);
  client.set_write_timeout(static_cast<time_t>(config.http_timeout_s), 0);
  client.set_connection_timeout(static_cast<time_t>(config.connect_timeout_s), 0);
  client.set_max_timeout(attempt_budget_ms);

  duckdb_httplib_openssl::Headers headers;
  if (!config.api_key.empty()) {
    headers.emplace("Authorization", "Bearer " + config.api_key);
  }

  ProviderResponse result;
  string received;
  bool cancelled = false;
  auto receiver = [&context, &received, &cancelled](const char* data, size_t data_length) {
    if (context.IsInterrupted()) {
      cancelled = true;
      return false;
    }
    received.append(data, data_length);
    return true;
  };
  auto progress = [&context](size_t, size_t) { return !context.IsInterrupted(); };

  client.set_read_timeout(static_cast<time_t>(config.http_timeout_s), 0);
  auto response =
      client.Post(request.path, headers, request.body, "application/json", receiver, progress);
  if (cancelled || context.IsInterrupted()) {
    throw InterruptException();
  }
  if (!response) {
    result.transport_failure = true;
    result.error = "AI provider request failed: " + to_string(response.error());
    return result;
  }
  if (response->body.empty()) {
    response->body = std::move(received);
  }
  if (response->status < 200 || response->status >= 300) {
    result.status = response->status;
    result.error = "AI provider returned HTTP " + to_string(response->status) + ": " +
                   ::hyleon::common::text::BoundedTextPreview(response->body);
    return result;
  }
  result.ok = true;
  result.body = std::move(response->body);
  return result;
}

idx_t RetryDelayMs(idx_t backoff_ms, idx_t attempt) {
  idx_t delay = backoff_ms;
  for (idx_t step = 0; step < attempt && delay < kMaxAiRetryBackoffMs; step++) {
    delay *= 2;
  }
  return std::min(delay, kMaxAiRetryBackoffMs);
}

void RethrowIfCancelled(const ClientContext& context) {
  if (context.IsInterrupted()) {
    throw InterruptException();
  }
}

void SleepUntilDeadline(const AIRequestClock::time_point& wake_at, const ClientContext& context) {
  while (true) {
    RethrowIfCancelled(context);
    const auto now = AIRequestClock::now();
    if (now >= wake_at) {
      return;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(wake_at - now);
    std::this_thread::sleep_for(std::min(remaining, kAiCancelSleepSlice));
  }
}

void RequireTotalTimeout(const AIProviderConfig& config, idx_t attempts) {
  throw IOException(
      "AI provider request to %s exceeded ai_total_timeout_s=%llu after %llu attempt(s)",
      config.base_url, config.total_timeout_s, attempts);
}

string PostProviderRequest(const AIProviderConfig& config, const ProviderRequest& request,
                           const ClientContext& context) {
  const auto deadline = AIRequestClock::now() + std::chrono::seconds(config.total_timeout_s);
  auto gate = AIProviderGate::For(config.base_url);
  for (idx_t attempt = 0;; attempt++) {
    RethrowIfCancelled(context);
    ProviderResponse outcome;
    {
      AIProviderSlot const slot(gate, context, config.max_concurrency, deadline);
      if (slot.TimedOut()) {
        RequireTotalTimeout(config, attempt);
      }
      RethrowIfCancelled(context);
      auto attempt_budget_ms = RemainingMilliseconds(deadline);
      if (attempt_budget_ms <= 0) {
        RequireTotalTimeout(config, attempt);
      }
      outcome = PostOnce(config, request, attempt_budget_ms, context);
    }
    RethrowIfCancelled(context);
    if (outcome.ok) {
      return std::move(outcome.body);
    }
    const bool retryable = outcome.transport_failure || IsRetryableHttpStatus(outcome.status);
    if (!retryable || attempt >= config.retries) {
      throw IOException("%s", outcome.error);
    }
    const auto wake_at = AIRequestClock::now() +
                         std::chrono::milliseconds(RetryDelayMs(config.retry_backoff_ms, attempt));
    if (wake_at >= deadline) {
      RequireTotalTimeout(config, attempt + 1);
    }
    SleepUntilDeadline(wake_at, context);
  }
}

string CallResponsesProvider(const AIProviderConfig& config, const OpenAIChatRequest& request,
                             const ClientContext& context) {
  auto url = DecomposeProviderURL(config.base_url);
  auto body = BuildOpenAIResponsesBody(config, request);
  return ExtractResponsesOutputText(PostProviderRequest(
      config,
      {::hyleon::common::text::UriOrigin(url), url.remainder + "/responses", std::move(body)},
      context));
}

string CallChatCompletionsProvider(const AIProviderConfig& config, const OpenAIChatRequest& request,
                                   const ClientContext& context) {
  auto url = DecomposeProviderURL(config.base_url);
  auto body = BuildChatCompletionsBody(config, request);
  return ExtractChatCompletionsText(PostProviderRequest(
      config,
      {::hyleon::common::text::UriOrigin(url), ChatCompletionsPath(config, url), std::move(body)},
      context));
}

string CallOpenAICompatible(const AIProviderConfig& config, const OpenAIChatRequest& request,
                            const ClientContext& context) {
  if (config.chat_completions) {
    return CallChatCompletionsProvider(config, request, context);
  }
  return CallResponsesProvider(config, request, context);
}

string BuildBatchPrompt(const vector<string>& prompts, const string& schema) {
  vector<string> items;
  items.reserve(prompts.size());
  for (idx_t i = 0; i < prompts.size(); i++) {
    items.push_back(::hyleon::common::json::JsonObjectElements(
        {{"index", std::to_string(i)}, {"prompt", ::hyleon::common::json::JsonQuote(prompts[i])}}));
  }
  const string payload = ::hyleon::common::json::JsonObjectElements(
      {{"items", ::hyleon::common::json::JsonArrayElements(items, false)}});

  if (schema.empty()) {
    return "Evaluate every item in this JSON payload. Each item contains a fully rendered prompt. "
           "Return only one JSON object with a results array. Every result item must be a JSON "
           "object with exactly two fields: \"index\" (the integer index of the item, copied "
           "from the input) and \"result\" (a JSON string containing only the result text for "
           "that prompt). The array order does not matter; the index field identifies the item. "
           "Do not return any other fields, markdown, or commentary.\n\n" +
           payload;
  }
  return "Evaluate every item in this JSON payload. Each item contains a fully rendered prompt. "
         "Return only one JSON object with a results array. Every result item must be a JSON "
         "object with exactly two fields: \"index\" (the integer index of the item, copied from "
         "the input) and \"result\" (a JSON value that conforms to this JSON schema). The array "
         "order does not matter; the index field identifies the item. Do not return any other "
         "fields, markdown, or commentary.\n\nSchema:\n" +
         schema + "\n\nPayload:\n" + payload;
}

}

::hyleon::common::json::JSONDocument ReadAIRequestOptionsDocument(const string& options) {
  auto doc = ParseJSONResponse(options, 0, "ai_request_options");
  auto* root = doc.Root();
  if (!::hyleon::common::json::JSONIsObject(root)) {
    throw InvalidInputException("ai_request_options must be a JSON object; got: %s",
                                ::hyleon::common::text::BoundedTextPreview(options));
  }
  return doc;
}

namespace {

bool StartsUnsupportedPlaceholder(const string& prompt_template, idx_t brace) {
  std::string_view rest(prompt_template);
  rest.remove_prefix(brace + 1);
  if (rest.empty()) {
    return false;
  }
  if (rest[0] == '}') {
    return true;
  }
  if (!::hyleon::common::text::IsIdentifierStart(rest[0])) {
    return false;
  }
  size_t length = 1;
  while (length < rest.size()) {
    const char c = rest[length];
    if (c == '}') {
      return true;
    }
    if (!::hyleon::common::text::IsIdentifierChar(c)) {
      return false;
    }
    length++;
  }
  return false;
}

}

string RenderAIPrompt(const string& prompt_template, const vector<string>& arguments) {
  string output;
  output.reserve(prompt_template.size());
  idx_t required_count = 0;
  for (idx_t i = 0; i < prompt_template.size(); i++) {
    if (prompt_template[i] == '{' && StartsUnsupportedPlaceholder(prompt_template, i)) {
      throw InvalidInputException(
          "prompt template has an unsupported placeholder at offset %llu: arguments are named "
          "{0}, {1}, ... by position, not {} or {name}",
          i);
    }
    if (prompt_template[i] == '{' && i + 2 < prompt_template.size() &&
        ::hyleon::common::text::IsDecimalDigit(prompt_template[i + 1])) {
      idx_t cursor = i + 1;
      idx_t argument_index = 0;
      bool index_too_large = false;
      while (cursor < prompt_template.size() &&
             ::hyleon::common::text::IsDecimalDigit(prompt_template[cursor])) {
        const auto digit = static_cast<idx_t>(prompt_template[cursor] - '0');
        if (argument_index > (std::numeric_limits<idx_t>::max() - 1 - digit) / 10) {
          index_too_large = true;
        } else if (!index_too_large) {
          argument_index = argument_index * 10 + digit;
        }
        cursor++;
      }
      if (cursor < prompt_template.size() && prompt_template[cursor] == '}') {
        if (index_too_large) {
          throw InvalidInputException(
              "prompt template has a placeholder at offset %llu whose argument index is too "
              "large: a template can name at most %llu arguments",
              i, std::numeric_limits<idx_t>::max());
        }
        if (argument_index + 1 > required_count) {
          required_count = argument_index + 1;
        }
        if (argument_index < arguments.size()) {
          output += arguments[argument_index];
        }
        i = cursor;
        continue;
      }
    }
    output += prompt_template[i];
  }
  if (arguments.size() < required_count) {
    throw InvalidInputException("prompt template references argument {%llu}, got %llu arguments",
                                required_count - 1, arguments.size());
  }
  if (arguments.size() > required_count) {
    throw InvalidInputException(
        "prompt template names %llu argument(s), so %llu value(s) belong to it, got %llu",
        required_count, required_count, arguments.size());
  }
  return output;
}

string ExecuteAIEval(ClientContext& context, const AIProviderConfig& config, AIResultKind kind,
                     const string& schema, const string& prompt, const vector<ImagePayload>& images,
                     const string& system_prompt) {
  OpenAIChatRequest request;
  request.system_prompt = system_prompt;
  request.json_response = kind == AIResultKind::JSON;
  if (kind == AIResultKind::JSON) {
    request.prompt = BuildStructuredJSONPrompt(schema, prompt);
    request.schema = schema;
  } else {
    request.prompt = prompt;
  }
  request.images = images;
  auto content = CallOpenAICompatible(config, request, context);
  return kind == AIResultKind::JSON ? NormalizeJSONOutput(std::move(content)) : content;
}

bool ExecuteAIPred(ClientContext& context, const AIProviderConfig& config, const string& prompt,
                   const vector<ImagePayload>& images, const string& system_prompt) {
  OpenAIChatRequest request;
  request.system_prompt = system_prompt;
  request.prompt = BuildAIPredPrompt(prompt);
  request.schema = AIPredSchema();
  request.json_response = true;
  request.images = images;
  return ParseAIPredResponse(CallOpenAICompatible(config, request, context));
}

vector<bool> ExecuteAIPredBatch(ClientContext& context, const AIProviderConfig& config,
                                const vector<string>& prompts, const string& system_prompt) {
  vector<string> rendered;
  rendered.reserve(prompts.size());
  for (const auto& prompt : prompts) {
    rendered.push_back(BuildAIPredPrompt(prompt));
  }
  auto results = ExecuteAIEvalBatch(context, config, rendered, AIPredSchema(), system_prompt);
  vector<bool> answers;
  answers.reserve(results.size());
  for (auto& result : results) {
    answers.push_back(ParseAIPredResponse(result));
  }
  return answers;
}

vector<string> ExecuteAIEvalBatch(ClientContext& context, const AIProviderConfig& config,
                                  const vector<string>& prompts, const string& schema,
                                  const string& system_prompt) {
  OpenAIChatRequest request;
  request.system_prompt = system_prompt;
  request.prompt = BuildBatchPrompt(prompts, schema);
  request.schema = schema;
  request.batch = true;
  request.json_response = true;
  auto content = CallOpenAICompatible(config, request, context);
  auto results = ExtractIndexedResultsArray(content, schema.empty());
  if (results.size() != prompts.size()) {
    throw InvalidInputException("LLM batch response returned %llu results for %llu inputs",
                                results.size(), prompts.size());
  }
  if (!schema.empty()) {
    for (auto& result : results) {
      result = NormalizeJSONOutput(std::move(result));
    }
  }
  return results;
}

}
