#include "hyleon/server/pod_client.hpp"

#include <curl/curl.h>
#include <cstddef>

#include <curl/easy.h>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hyleon/common/text/base64.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/worker_pod_template.hpp"

using namespace ::hyleon::common;

namespace hyleon::server {

namespace {

struct HttpResponse {
  int64_t status = 0;
  std::string body;
  std::string error;
};

std::string Trim(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::string Unquote(std::string value) {
  if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                            (value.front() == '\'' && value.back() == '\''))) {
    return value.substr(1, value.size() - 2);
  }
  return value;
}

std::string ReadFile(const std::string& path) {
  const std::ifstream input(path);
  if (!input) {
    throw PodClientError("cannot read " + path);
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

std::string DecodeKubeconfigBase64(std::string_view input) {
  std::string compact;
  compact.reserve(input.size());
  for (const char character : input) {
    if (!::hyleon::common::IsAsciiSpace(character)) {
      compact.push_back(character);
    }
  }
  std::string output;
  if (!::hyleon::common::Base64Decode(compact, output)) {
    throw PodClientError("invalid base64 data in kubeconfig");
  }
  return output;
}

size_t CurlWrite(char* data, size_t size, size_t count, void* target) {
  const std::size_t length = size * count;
  static_cast<std::string*>(target)->append(data, length);
  return length;
}

std::optional<std::string> KubeconfigValue(const std::string& text, std::string_view key) {
  std::istringstream stream(text);
  std::string line;
  const std::string prefix = std::string(key) + ":";
  while (std::getline(stream, line)) {
    const std::string trimmed = Trim(line);
    if (trimmed.starts_with(prefix)) {
      return Unquote(Trim(trimmed.substr(prefix.size())));
    }
  }
  return std::nullopt;
}

HttpResponse Perform(CURL* curl, const KubernetesAccess& access, const std::string& method,
                     const std::string& path, const std::string& body) {
  HttpResponse response;
  curl_easy_reset(curl);
  curl_easy_setopt(curl, CURLOPT_URL, (access.server + path).c_str());
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWrite);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, access.insecure_skip_tls_verify ? 0L : 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, access.insecure_skip_tls_verify ? 0L : 2L);
  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Accept: application/json");
  if (!access.token.empty()) {
    const std::string authorization = "Authorization: Bearer " + access.token;
    headers = curl_slist_append(headers, authorization.c_str());
  }
  if (!body.empty()) {
    headers = curl_slist_append(headers, "Content-Type: application/json");
  }
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  if (!body.empty()) {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
  }
  curl_blob ca_blob{};
  curl_blob cert_blob{};
  curl_blob key_blob{};
  if (!access.ca_cert.empty()) {
    ca_blob.data = const_cast<char*>(access.ca_cert.data());
    ca_blob.len = access.ca_cert.size();
    ca_blob.flags = CURL_BLOB_COPY;
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &ca_blob);
  }
  if (!access.client_cert.empty()) {
    cert_blob.data = const_cast<char*>(access.client_cert.data());
    cert_blob.len = access.client_cert.size();
    cert_blob.flags = CURL_BLOB_COPY;
    curl_easy_setopt(curl, CURLOPT_SSLCERT_BLOB, &cert_blob);
  }
  if (!access.client_key.empty()) {
    key_blob.data = const_cast<char*>(access.client_key.data());
    key_blob.len = access.client_key.size();
    key_blob.flags = CURL_BLOB_COPY;
    curl_easy_setopt(curl, CURLOPT_SSLKEY_BLOB, &key_blob);
  }
  const CURLcode code = curl_easy_perform(curl);
  if (code != CURLE_OK) {
    response.error = curl_easy_strerror(code);
  }
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  curl_slist_free_all(headers);
  return response;
}

std::string NamespacePrefix(const std::string& namespace_name) {
  return "/api/v1/namespaces/" + namespace_name + "/pods";
}

std::size_t FindMatchingBrace(const std::string& text, std::size_t open) {
  int depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (std::size_t index = open; index < text.size(); ++index) {
    const char character = text[index];
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (character == '\\') {
        escaped = true;
      } else if (character == '"') {
        in_string = false;
      }
      continue;
    }
    if (character == '"') {
      in_string = true;
    } else if (character == '{') {
      ++depth;
    } else if (character == '}') {
      --depth;
      if (depth == 0) {
        return index;
      }
    }
  }
  return std::string::npos;
}

std::string FindObject(const std::string& text, std::string_view key) {
  const std::string needle = std::string("\"") + std::string(key) + "\":{";
  const std::size_t position = text.find(needle);
  if (position == std::string::npos) {
    return {};
  }
  const std::size_t open = position + needle.size() - 1;
  const std::size_t close = FindMatchingBrace(text, open);
  if (close == std::string::npos) {
    return {};
  }
  return text.substr(open, close - open + 1);
}

std::string FindString(const std::string& text, std::string_view key) {
  const std::string needle = std::string("\"") + std::string(key) + "\":";
  std::size_t position = text.find(needle);
  if (position == std::string::npos) {
    return {};
  }
  position += needle.size();
  while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position])) != 0) {
    ++position;
  }
  if (position >= text.size() || text[position] != '"') {
    return {};
  }
  ++position;
  std::string value;
  while (position < text.size()) {
    const char character = text[position++];
    if (character == '\\' && position < text.size()) {
      value.push_back(text[position++]);
    } else if (character == '"') {
      break;
    } else {
      value.push_back(character);
    }
  }
  return value;
}

std::vector<WorkerPodInfo> ParseWorkerPods(const std::string& body) {
  std::vector<WorkerPodInfo> pods;
  const std::string needle = "\"items\":[";
  std::size_t position = body.find(needle);
  if (position == std::string::npos) {
    return pods;
  }
  position += needle.size();
  while (position < body.size()) {
    while (
        position < body.size() &&
        (std::isspace(static_cast<unsigned char>(body[position])) != 0 || body[position] == ',')) {
      ++position;
    }
    if (position >= body.size() || body[position] == ']') {
      break;
    }
    if (body[position] != '{') {
      break;
    }
    const std::size_t close = FindMatchingBrace(body, position);
    if (close == std::string::npos) {
      break;
    }
    const std::string item = body.substr(position, close - position + 1);
    const std::string metadata = FindObject(item, "metadata");
    const std::string name = FindString(metadata, "name");
    if (name.starts_with("hyleon-worker-")) {
      WorkerPodInfo info;
      info.name = name;
      const std::string status = FindObject(item, "status");
      info.phase = FindString(status, "phase");
      if (info.phase.empty()) {
        info.phase = "Unknown";
      }
      pods.push_back(std::move(info));
    }
    position = close + 1;
  }
  return pods;
}

}

KubernetesAccess LoadKubernetesAccess(const CoordinatorConfig& config) {
  KubernetesAccess access;
  if (!config.kubeconfig.empty()) {
    const std::string text = ReadFile(config.kubeconfig);
    access.server = KubeconfigValue(text, "server").value_or("");
    access.token = KubeconfigValue(text, "token").value_or("");
    access.insecure_skip_tls_verify =
        KubeconfigValue(text, "insecure-skip-tls-verify").value_or("false") == "true";
    if (const auto data = KubeconfigValue(text, "certificate-authority-data")) {
      access.ca_cert = DecodeKubeconfigBase64(*data);
    } else if (const auto path = KubeconfigValue(text, "certificate-authority")) {
      access.ca_cert = ReadFile(*path);
    }
    if (const auto data = KubeconfigValue(text, "client-certificate-data")) {
      access.client_cert = DecodeKubeconfigBase64(*data);
    } else if (const auto path = KubeconfigValue(text, "client-certificate")) {
      access.client_cert = ReadFile(*path);
    }
    if (const auto data = KubeconfigValue(text, "client-key-data")) {
      access.client_key = DecodeKubeconfigBase64(*data);
    } else if (const auto path = KubeconfigValue(text, "client-key")) {
      access.client_key = ReadFile(*path);
    }
  } else {
    access.server = config.api_server;
    access.token = ReadFile("/var/run/secrets/kubernetes.io/serviceaccount/token");
    access.ca_cert = ReadFile("/var/run/secrets/kubernetes.io/serviceaccount/ca.crt");
  }
  if (access.server.empty()) {
    throw PodClientError("kubernetes server is empty");
  }
  if (access.server.ends_with("/")) {
    access.server.pop_back();
  }
  if (access.token.empty() && access.client_cert.empty()) {
    throw PodClientError("kubernetes credentials are missing");
  }
  return access;
}

namespace {

void* InitializeCurl() {
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    throw PodClientError("cannot initialize libcurl");
  }
  return curl_easy_init();
}

}

ServerlessKubernetesPodClient::ServerlessKubernetesPodClient(const CoordinatorConfig& config)
    : access_(LoadKubernetesAccess(config)),
      namespace_(config.worker_namespace),
      curl_(InitializeCurl()) {
  if (curl_ == nullptr) {
    throw PodClientError("cannot initialize libcurl");
  }
}

ServerlessKubernetesPodClient::~ServerlessKubernetesPodClient() {
  if (curl_ != nullptr) {
    curl_easy_cleanup(static_cast<CURL*>(curl_));
  }
}

std::vector<WorkerPodInfo> ServerlessKubernetesPodClient::ListWorkerPods() {
  const HttpResponse response =
      Perform(static_cast<CURL*>(curl_), access_, "GET", NamespacePrefix(namespace_), "");
  if (!response.error.empty()) {
    throw PodClientError("list ServerlessWorker Pods: " + response.error);
  }
  if (response.status != 200) {
    throw PodClientError("list ServerlessWorker Pods returned HTTP " +
                         std::to_string(response.status) + ": " + response.body.substr(0, 500));
  }
  return ParseWorkerPods(response.body);
}

void ServerlessKubernetesPodClient::CreateWorkerPod(
    const std::string& pod_name, const ServerlessWorkerPodTemplate& pod_template) {
  const std::string body = pod_template.Render(pod_name);
  const HttpResponse response =
      Perform(static_cast<CURL*>(curl_), access_, "POST", NamespacePrefix(namespace_), body);
  if (!response.error.empty()) {
    throw PodClientError("create Pod " + pod_name + ": " + response.error);
  }
  if (response.status != 200 && response.status != 201 && response.status != 202 &&
      response.status != 409) {
    throw PodClientError("create Pod " + pod_name + " returned HTTP " +
                         std::to_string(response.status) + ": " + response.body.substr(0, 500));
  }
}

void ServerlessKubernetesPodClient::DeleteWorkerPod(const std::string& pod_name) {
  const std::string body = R"({"apiVersion":"v1","kind":"DeleteOptions","gracePeriodSeconds":0})";
  const HttpResponse response = Perform(static_cast<CURL*>(curl_), access_, "DELETE",
                                        NamespacePrefix(namespace_) + "/" + pod_name, body);
  if (!response.error.empty()) {
    throw PodClientError("delete Pod " + pod_name + ": " + response.error);
  }
  if (response.status != 200 && response.status != 202 && response.status != 404) {
    throw PodClientError("delete Pod " + pod_name + " returned HTTP " +
                         std::to_string(response.status) + ": " + response.body.substr(0, 500));
  }
}

std::unique_ptr<ServerlessPodClient> MakeKubernetesPodClient(const CoordinatorConfig& config) {
  return std::make_unique<ServerlessKubernetesPodClient>(config);
}

}
