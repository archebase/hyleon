#include "hyleon/sql/functions/algorithm_options.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/extension/session_option.hpp"
#include "duckdb/main/config.hpp"
#include "hyleon/common/text/string_util.hpp"
using namespace ::duckdb;
namespace hyleon::extension {}
using namespace hyleon::extension;
using namespace ::hyleon::common;

namespace hyleon::sql {

void RegisterAlgorithmOptions(DatabaseInstance& instance) {
  auto& config = DBConfig::GetConfig(instance);
  RegisterSessionOptions(config, ALGORITHM_OPTIONS());
}

string GetAlgorithmGatewayUrl(ClientContext& context) {
  return TrimTrailingSlashes(
      ReadOptionText(context, ALGORITHM_OPTIONS(), kAlgorithmOptionGatewayUrl));
}

idx_t GetAlgorithmTimeoutMs(ClientContext& context) {
  return ReadOptionCount(context, ALGORITHM_OPTIONS(), kAlgorithmOptionTimeoutMs);
}

idx_t GetAlgorithmConnectTimeoutMs(ClientContext& context) {
  return ReadOptionCount(context, ALGORITHM_OPTIONS(), kAlgorithmOptionConnectTimeoutMs);
}

idx_t GetAlgorithmBatchRows(ClientContext& context) {
  return ReadOptionCount(context, ALGORITHM_OPTIONS(), kAlgorithmOptionBatchRows);
}

AlgorithmGatewayConfig ResolveAlgorithmGatewayConfig(ClientContext& context) {
  AlgorithmGatewayConfig config;
  config.base_url = GetAlgorithmGatewayUrl(context);
  if (config.base_url.empty()) {
    throw InvalidInputException(
        "%s must name the algorithm gateway, for example http://127.0.0.1:8090",
        kAlgorithmOptionGatewayUrl);
  }
  config.timeout_ms = GetAlgorithmTimeoutMs(context);
  config.connect_timeout_ms = GetAlgorithmConnectTimeoutMs(context);
  return config;
}

}
