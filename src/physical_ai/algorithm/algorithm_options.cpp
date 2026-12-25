#include "algorithm_options.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "session_option.hpp"
#include "string_util.hpp"

namespace duckdb::physical_ai {

void RegisterAlgorithmOptions(DatabaseInstance& instance) {
  auto& config = DBConfig::GetConfig(instance);
  RegisterSessionOptions(config, ALGORITHM_OPTIONS());
}

string GetAlgorithmGatewayUrl(ClientContext& context) {
  return TrimTrailingSlashes(
      ReadOptionText(context, ALGORITHM_OPTIONS(), ALGORITHM_OPTION_GATEWAY_URL));
}

idx_t GetAlgorithmTimeoutMs(ClientContext& context) {
  return ReadOptionCount(context, ALGORITHM_OPTIONS(), ALGORITHM_OPTION_TIMEOUT_MS);
}

idx_t GetAlgorithmConnectTimeoutMs(ClientContext& context) {
  return ReadOptionCount(context, ALGORITHM_OPTIONS(), ALGORITHM_OPTION_CONNECT_TIMEOUT_MS);
}

idx_t GetAlgorithmBatchRows(ClientContext& context) {
  return ReadOptionCount(context, ALGORITHM_OPTIONS(), ALGORITHM_OPTION_BATCH_ROWS);
}

AlgorithmGatewayConfig ResolveAlgorithmGatewayConfig(ClientContext& context) {
  AlgorithmGatewayConfig config;
  config.base_url = GetAlgorithmGatewayUrl(context);
  if (config.base_url.empty()) {
    throw InvalidInputException(
        "%s must name the algorithm gateway, for example http://127.0.0.1:8090",
        ALGORITHM_OPTION_GATEWAY_URL);
  }
  config.timeout_ms = GetAlgorithmTimeoutMs(context);
  config.connect_timeout_ms = GetAlgorithmConnectTimeoutMs(context);
  return config;
}

}
