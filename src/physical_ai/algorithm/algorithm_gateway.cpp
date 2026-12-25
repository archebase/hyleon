#include "algorithm_gateway.hpp"

#include "algorithm_framing.hpp"
#include "algorithm_options.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "httplib.hpp"
#include "json_reader.hpp"
#include "pgwire/identifier_char.hpp"
#include "pgwire/uri.hpp"
#include "string_util.hpp"
#include "yyjson.hpp"

#include <cstdlib>
#include <ctime>
#include <utility>

namespace duckdb::physical_ai {
namespace {

struct GatewayEndpoint {
  string origin;
  string path_prefix;
};

string RefusalMessage(const string& body);

GatewayEndpoint SplitGatewayUrl(const string& base_url) {
  auto parts = hyleon::pgwire::UriHttpEndpoint(ALGORITHM_OPTION_GATEWAY_URL, base_url);
  if (parts.authority.empty()) {
    throw InvalidInputException("%s '%s' names no host", ALGORITHM_OPTION_GATEWAY_URL, base_url);
  }
  GatewayEndpoint endpoint;
  endpoint.origin = hyleon::pgwire::UriOrigin(parts);
  endpoint.path_prefix = std::move(parts.remainder);
  return endpoint;
}

string AlgorithmEndpoint(const string& job) {
  if (job.empty()) {
    throw InvalidInputException("execute_job needs a job name");
  }
  for (char const character : job) {
    if (!hyleon::pgwire::IsIdentifierChar(character) && character != '-' && character != '.') {
      throw InvalidInputException(
          "algorithm job name '%s' may only carry letters, digits, '_', '-' "
          "and '.'",
          job);
    }
  }
  return "/v1/run/" + job;
}

constexpr const char* ALGORITHM_CONTENT_TYPE = "application/octet-stream";

string PostGateway(const AlgorithmGatewayConfig& config, const string& endpoint_path,
                   const string& body) {
  const auto endpoint = SplitGatewayUrl(config.base_url);
  const auto read_seconds = static_cast<time_t>(config.timeout_ms / 1000);
  const auto read_microseconds = static_cast<time_t>((config.timeout_ms % 1000) * 1000);
  const auto connect_seconds = static_cast<time_t>(config.connect_timeout_ms / 1000);
  const auto connect_microseconds = static_cast<time_t>((config.connect_timeout_ms % 1000) * 1000);
  duckdb_httplib_openssl::Client client(endpoint.origin);
  client.set_read_timeout(read_seconds, read_microseconds);
  client.set_write_timeout(read_seconds, read_microseconds);
  client.set_connection_timeout(connect_seconds, connect_microseconds);

  const duckdb_httplib_openssl::Headers headers;
  auto response =
      client.Post(endpoint.path_prefix + endpoint_path, headers, body, ALGORITHM_CONTENT_TYPE);
  if (!response) {
    throw IOException("algorithm gateway request to %s%s failed: %s", endpoint.origin,
                      endpoint_path, to_string(response.error()));
  }
  if (response->status < 200 || response->status >= 300) {
    throw IOException("algorithm gateway returned HTTP %d: %s", response->status,
                      RefusalMessage(response->body));
  }
  return response->body;
}

string RefusalMessage(const string& body) {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = physical_ai::JSONDocument::Parse(body, 0, error);
  string message;
  if (physical_ai::TryReadJSONStringField(document.Root(), "message", message) &&
      !message.empty()) {
    return physical_ai::BoundedTextPreview(message);
  }
  if (!document) {
    return "the refusal body is not valid JSON: " + physical_ai::FormatJSONError(error) +
           "; got: " + physical_ai::BoundedTextPreview(body);
  }
  return physical_ai::BoundedTextPreview(body);
}

}

AlgorithmMessage RunAlgorithmBatch(ClientContext& context, const string& job,
                                   const AlgorithmMessage& request) {
  const auto config = ResolveAlgorithmGatewayConfig(context);
  const auto endpoint = AlgorithmEndpoint(job);
  const auto body = EncodeAlgorithmMessage(request);
  return DecodeAlgorithmMessage(PostGateway(config, endpoint, body));
}

}
