#include "ai_mock_server.hpp"

#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/testing/http_mock_server.hpp"

#include <asm-generic/socket.h>
#include <bits/types/struct_timeval.h>
#include <sys/socket.h>
#include <array>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;
using namespace ::hyleon::testing;

namespace hyleon::testing {
namespace {

std::string JsonUnescape(const std::string& value) {
  std::string result;
  result.reserve(value.size());
  bool escaped = false;
  for (char const c : value) {
    if (escaped) {
      switch (c) {
        case 'n':
          result.push_back('\n');
          break;
        case 'r':
          result.push_back('\r');
          break;
        case 't':
          result.push_back('\t');
          break;
        default:
          result.push_back(c);
          break;
      }
      escaped = false;
    } else if (c == '\\') {
      escaped = true;
    } else {
      result.push_back(c);
    }
  }
  return result;
}

std::string ExtractInputText(const std::string& body) {
  constexpr const char* marker = R"("text":")";
  auto start = body.rfind(marker);
  if (start == std::string::npos) {
    return "";
  }
  start += std::strlen(marker);
  std::string raw;
  bool escaped = false;
  for (auto pos = start; pos < body.size(); pos++) {
    auto c = body[pos];
    if (escaped) {
      raw.push_back('\\');
      raw.push_back(c);
      escaped = false;
    } else if (c == '\\') {
      escaped = true;
    } else if (c == '"') {
      break;
    } else {
      raw.push_back(c);
    }
  }
  return JsonUnescape(raw);
}

std::string ExtractModel(const std::string& body) {
  constexpr const char* marker = R"("model":")";
  auto start = body.find(marker);
  if (start == std::string::npos) {
    return "mock-model";
  }
  start += std::strlen(marker);
  auto end = body.find('"', start);
  return end == std::string::npos ? "mock-model" : JsonUnescape(body.substr(start, end - start));
}

std::string ExtractPrompt(const std::string& text) {
  constexpr const char* prompt_marker = "Prompt:\n";
  auto pos = text.rfind(prompt_marker);
  if (pos != std::string::npos) {
    return text.substr(pos + std::strlen(prompt_marker));
  }
  constexpr const char* predicate_marker = "Predicate:\n";
  pos = text.rfind(predicate_marker);
  if (pos != std::string::npos) {
    return text.substr(pos + std::strlen(predicate_marker));
  }
  return text;
}

std::string JsonEscapeUnicode(const std::string& value) {
  std::string result;
  for (size_t i = 0; i < value.size();) {
    auto c = static_cast<uint32_t>(static_cast<unsigned char>(value[i]));
    if (c < 0x80) {
      const auto start = i;
      while (i < value.size() && static_cast<unsigned char>(value[i]) < 0x80) {
        i++;
      }
      result += ::hyleon::common::json::JsonEscape(value.substr(start, i - start));
      continue;
    }
    uint32_t code_point = 0;
    size_t length = 0;
    if ((c & 0xE0U) == 0xC0U) {
      code_point = c & 0x1FU;
      length = 2;
    } else if ((c & 0xF0U) == 0xE0U) {
      code_point = c & 0x0FU;
      length = 3;
    } else if ((c & 0xF8U) == 0xF0U) {
      code_point = c & 0x07U;
      length = 4;
    } else {
      i++;
      continue;
    }
    if (i + length > value.size()) {
      i++;
      continue;
    }
    for (size_t k = 1; k < length; k++) {
      code_point = (code_point << 6U) |
                   (static_cast<uint32_t>(static_cast<unsigned char>(value[i + k])) & 0x3FU);
    }
    i += length;
    if (code_point <= 0xFFFF) {
      std::array<char, 8> buffer{};
      const int written = snprintf(buffer.data(), buffer.size(), "\\u%04x", code_point);
      if (written < 0 || static_cast<size_t>(written) >= buffer.size()) {
        throw std::runtime_error("could not escape a code point");
      }
      result += buffer.data();
    } else {
      code_point -= 0x10000;
      std::array<char, 16> buffer{};
      const int written = snprintf(buffer.data(), buffer.size(), "\\u%04x\\u%04x",
                                   0xD800 + (code_point >> 10U), 0xDC00 + (code_point & 0x3FFU));
      if (written < 0 || static_cast<size_t>(written) >= buffer.size()) {
        throw std::runtime_error("could not escape a surrogate pair");
      }
      result += buffer.data();
    }
  }
  return result;
}

std::vector<std::string> ExtractBatchPrompts(const std::string& text) {
  std::vector<std::string> prompts;
  constexpr const char* marker = R"("prompt":")";
  for (size_t pos = text.find(marker); pos != std::string::npos;
       pos = text.find(marker, pos + std::strlen(marker))) {
    pos += std::strlen(marker);
    std::string raw;
    bool escaped = false;
    for (; pos < text.size(); pos++) {
      auto c = text[pos];
      if (escaped) {
        raw.push_back('\\');
        raw.push_back(c);
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '\"') {
        break;
      } else {
        raw.push_back(c);
      }
    }
    prompts.push_back(JsonUnescape(raw));
  }
  return prompts;
}

std::string ResponseText(const std::string& body) {
  auto text = ExtractInputText(body);
  auto prompt = ExtractPrompt(text);
  auto model = ExtractModel(body);
  auto reverse = body.find("MOCK_REVERSE") != std::string::npos;
  auto image_count = 0;
  for (size_t pos = body.find(";base64,"); pos != std::string::npos;
       pos = body.find(";base64,", pos + 1)) {
    image_count++;
  }

  if (text.find("\"items\"") != std::string::npos) {
    auto prompts = ExtractBatchPrompts(text);
    if (prompts.empty()) {
      prompts = {"batch-0", "batch-1"};
    }
    auto text_result =
        body.find(R"("result":{"type":"string"})") != std::string::npos ||
        text.find("a JSON string containing only the result text") != std::string::npos;
    const bool predicate_batch = text.find("Evaluate the following predicate") != std::string::npos;
    std::string results = "{\"results\":[";
    for (size_t k = 0; k < prompts.size(); k++) {
      auto i = reverse ? prompts.size() - 1 - k : k;
      if (k > 0) {
        results += ",";
      }
      auto item_prompt = ExtractPrompt(prompts[i]);
      std::string result;
      if (predicate_batch) {
        result = std::string("{\"answer\":") +
                 (item_prompt.find("? robot") != std::string::npos ? "true}" : "false}");
      } else if (text_result) {
        result = "\"mock:" + model + ":" + ::hyleon::common::json::JsonEscape(item_prompt) + "\"";
      } else {
        result = R"({"tag":")" + ::hyleon::common::json::JsonEscape(item_prompt) + "\"}";
      }
      results += "{\"index\":" + std::to_string(i) + ",\"result\":" + result + "}";
    }
    return results + "]}";
  }

  if (body.find("\"answer\"") != std::string::npos ||
      text.find("Evaluate the following predicate") != std::string::npos) {
    return std::string("{\"answer\":") +
           (prompt.find("? robot") != std::string::npos ? "true}" : "false}");
  }

  if (body.find("\"json_schema\"") != std::string::npos ||
      body.find("\"json_object\"") != std::string::npos) {
    auto value = (image_count > 0 ? "image:" + std::to_string(image_count) + ":" : "") + prompt;
    return R"({"tag":")" + ::hyleon::common::json::JsonEscape(value) + "\"}";
  }

  return (image_count > 0 ? "image:" + std::to_string(image_count) + ":" : "") + "mock:" + model +
         ":" + prompt;
}

bool EndsWith(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string OkResponse(const std::string& content_type, const std::string& payload) {
  return "HTTP/1.1 200 OK\r\nContent-Type: " + content_type +
         "\r\nContent-Length: " + std::to_string(payload.size()) +
         "\r\nConnection: keep-alive\r\n\r\n" + payload;
}

std::string ChatCompletionsResponse(const std::string& body) {
  auto payload =
      "{\"id\":\"mock-chat\",\"object\":\"chat.completion\",\"choices\":[{\"index\":0,"
      "\"message\":{\"role\":\"assistant\",\"content\":\"" +
      ::hyleon::common::json::JsonEscape(ResponseText(body)) + R"("},"finish_reason":"stop"}]})";
  return OkResponse("application/json", payload);
}

std::string ResponsesStreamResponse(const std::string& body) {
  auto escape = body.find("MOCK_UNICODE") != std::string::npos ? JsonEscapeUnicode
                                                               : ::hyleon::common::json::JsonEscape;
  auto event =
      "event: response.output_text.done\ndata: "
      "{\"type\":\"response.output_text.done\",\"text\":\"" +
      escape(ResponseText(body)) + "\"}\n\n";
  return OkResponse("text/event-stream", event);
}

}

namespace {

// MOCK_RESULT_JSON:..MOCK_END in the request names a synthetic response body; the request
// carries it JSON-escaped inside the SSE payload, so the mock unescapes it before streaming.
std::string StaticResponseBody(const std::string& body) {
  constexpr const char* marker = "MOCK_RESULT_JSON:";
  const auto begin = body.find(marker);
  if (begin == std::string::npos) {
    return "";
  }
  const auto start = begin + std::strlen(marker);
  const auto end = body.find("MOCK_END", start);
  if (end == std::string::npos) {
    return "";
  }
  std::string result = body.substr(start, end - start);
  for (int layer = 0; layer < 2; layer++) {
    std::string unescaped;
    unescaped.reserve(result.size());
    for (size_t pos = 0; pos < result.size(); pos++) {
      if (result[pos] == '\\' && pos + 1 < result.size() &&
          (result[pos + 1] == '"' || result[pos + 1] == '\\')) {
        pos++;
        unescaped.push_back(result[pos]);
        continue;
      }
      unescaped.push_back(result[pos]);
    }
    result = std::move(unescaped);
  }
  return result;
}

std::string ResponsesStreamResponseWithBody(const std::string& text) {
  auto event =
      "event: response.output_text.done\ndata: "
      "{\"type\":\"response.output_text.done\",\"text\":\"" +
      ::hyleon::common::json::JsonEscape(text) + "\"}\n\n";
  return OkResponse("text/event-stream", event);
}

std::string MissingChoicesResponse() {
  return OkResponse("application/json",
                    R"({"id":"mock-chat","object":"chat.completion","choices":[]})");
}

std::string TruncatedResponsesStream() {
  return OkResponse("text/event-stream",
                    "event: response.output_text.done\ndata: {\"type\":\"response.output_text."
                    "done\",\"text\":\"cut\n\n");
}

std::string TruncatedChatCompletionsResponse() {
  return OkResponse("application/json", R"({"id":"mock-chat","choices":[{"index":0,"message":)");
}

std::string NonJSONResponsesStream() {
  return OkResponse("text/event-stream",
                    "event: response.output_text.done\ndata: not json at all\n\n");
}

std::string ErrorResponse() {
  auto payload = std::string(R"({"error":{"message":"mock provider exploded: )") +
                 std::string(600, 'x') + "\"}}";
  return "HTTP/1.1 500 Internal Server Error\r\nContent-Type: "
         "application/json\r\nContent-Length: " +
         std::to_string(payload.size()) + "\r\nConnection: keep-alive\r\n\r\n" + payload;
}

int64_t MarkerNumber(const std::string& body, const char* marker) {
  auto pos = body.rfind(marker);
  if (pos == std::string::npos) {
    return 0;
  }
  pos += std::strlen(marker);
  int64_t value = 0;
  while (pos < body.size() && ::hyleon::common::text::IsDecimalDigit(body[pos])) {
    value = value * 10 + (body[pos] - '0');
    pos++;
  }
  return value;
}

bool ParseFlakyMarker(const std::string& body, int& status, int64_t& failures) {
  constexpr const char* prefix = "MOCK_STATUS_";
  auto pos = body.find(prefix);
  if (pos == std::string::npos) {
    return false;
  }
  pos += std::strlen(prefix);
  const auto read_digits = [&body](size_t& at, int64_t& value) {
    value = 0;
    bool any = false;
    while (at < body.size() && ::hyleon::common::text::IsDecimalDigit(body[at])) {
      value = value * 10 + (body[at] - '0');
      any = true;
      at++;
    }
    return any;
  };
  int64_t refused_status = 0;
  if (!read_digits(pos, refused_status) || pos >= body.size() || body[pos] != '_') {
    return false;
  }
  pos++;
  int64_t refusal_count = 0;
  if (!read_digits(pos, refusal_count)) {
    return false;
  }
  status = static_cast<int>(refused_status);
  failures = refusal_count;
  return true;
}

std::string StatusResponse(int status) {
  const auto payload = std::string(R"({"error":{"message":"mock provider refused with )") +
                       std::to_string(status) + "\"}}";
  return "HTTP/1.1 " + std::to_string(status) +
         " Mock Refusal\r\nContent-Type: application/json\r\nContent-Length: " +
         std::to_string(payload.size()) + "\r\nConnection: keep-alive\r\n\r\n" + payload;
}

}

MockAiServer::~MockAiServer() {
  Stop();
}

void MockAiServer::Start() {
  if (Started()) {
    throw std::runtime_error("MockAiServer::Start called on a started server");
  }
  StartListening();
}

void MockAiServer::HandleConnection(int fd) {
  const timeval timeout{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  SpawnWorker(fd);
}

void MockAiServer::Serve(int fd) {
  while (ServeOne(fd)) {
  }
}

bool MockAiServer::ServeOne(int fd) {
  const auto request = ReadRequest(fd);
  if (!request) {
    return false;
  }
  EnterRequest();
  RecordRequest(*request);
  DelayResponse(request->body);
  std::string response;
  const int flaky_status = FlakyStatus(request->body);
  if (flaky_status != 0) {
    response = StatusResponse(flaky_status);
  } else if (request->body.find("MOCK_HTTP_500") != std::string::npos) {
    response = ErrorResponse();
  } else if (request->body.find("MOCK_NO_CHOICES") != std::string::npos) {
    response = MissingChoicesResponse();
  } else if (request->body.find("MOCK_TRUNCATED") != std::string::npos) {
    response = EndsWith(request->path, "/chat/completions") ? TruncatedChatCompletionsResponse()
                                                            : TruncatedResponsesStream();
  } else if (request->body.find("MOCK_NOT_JSON") != std::string::npos) {
    response = NonJSONResponsesStream();
  } else if (const auto static_body = StaticResponseBody(request->body); !static_body.empty()) {
    response = ResponsesStreamResponseWithBody(static_body);
  } else if (EndsWith(request->path, "/chat/completions")) {
    response = ChatCompletionsResponse(request->body);
  } else {
    response = ResponsesStreamResponse(request->body);
  }
  WriteResponse(fd, response);
  LeaveRequest();
  return true;
}

std::vector<std::string> MockAiServer::Requests(const std::string& fragment) const {
  std::vector<std::string> bodies;
  for (const auto& request : Records()) {
    if (request.body.find(fragment) != std::string::npos) {
      bodies.push_back(request.body);
    }
  }
  return bodies;
}

std::vector<std::string> MockAiServer::Paths() const {
  std::vector<std::string> paths;
  for (const auto& request : Records()) {
    paths.push_back(request.path);
  }
  return paths;
}

int64_t MockAiServer::RequestCount(const std::string& fragment) const {
  return static_cast<int64_t>(Requests(fragment).size());
}

int64_t MockAiServer::MaxConcurrentRequests() const {
  std::lock_guard<std::mutex> const guard(mutex_);
  return max_in_flight_;
}

void MockAiServer::EnterRequest() {
  std::lock_guard<std::mutex> const guard(mutex_);
  in_flight_++;
  max_in_flight_ = std::max(max_in_flight_, in_flight_);
}

void MockAiServer::LeaveRequest() {
  std::lock_guard<std::mutex> const guard(mutex_);
  in_flight_--;
}

void MockAiServer::DelayResponse(const std::string& body) {
  const auto delay_ms = MarkerNumber(body, "MOCK_DELAY_MS_");
  if (delay_ms > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
  }
}

int MockAiServer::FlakyStatus(const std::string& body) {
  int status = 0;
  int64_t failures = 0;
  if (!ParseFlakyMarker(body, status, failures)) {
    return 0;
  }
  const auto key = std::to_string(status) + "_" + std::to_string(failures);
  std::lock_guard<std::mutex> const guard(mutex_);
  const auto attempts = ++flaky_attempts_[key];
  return attempts <= failures ? status : 0;
}
}
