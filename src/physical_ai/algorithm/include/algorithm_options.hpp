#pragma once

#include <array>

#include "duckdb.hpp"
#include "session_option.hpp"

namespace duckdb::physical_ai {

static constexpr const char* ALGORITHM_OPTION_GATEWAY_URL = "algorithm_gateway_url";
static constexpr const char* ALGORITHM_OPTION_TIMEOUT_MS = "algorithm_timeout_ms";
static constexpr const char* ALGORITHM_OPTION_CONNECT_TIMEOUT_MS = "algorithm_connect_timeout_ms";
static constexpr const char* ALGORITHM_OPTION_BATCH_ROWS = "algorithm_batch_rows";
static constexpr const char* DEFAULT_ALGORITHM_GATEWAY_URL = "http://127.0.0.1:8090";
static constexpr idx_t DEFAULT_ALGORITHM_TIMEOUT_MS = 3600000;
static constexpr idx_t MAX_ALGORITHM_TIMEOUT_MS = 86400000;
static constexpr idx_t DEFAULT_ALGORITHM_CONNECT_TIMEOUT_MS = 30000;
static constexpr idx_t MAX_ALGORITHM_CONNECT_TIMEOUT_MS = 86400000;
static constexpr idx_t DEFAULT_ALGORITHM_BATCH_ROWS = 512;
static constexpr idx_t MAX_ALGORITHM_BATCH_ROWS = 65536;

inline const std::array<SessionOptionSpec, 4>& ALGORITHM_OPTIONS() {
  static const std::array<SessionOptionSpec, 4> spec = {{
      {ALGORITHM_OPTION_GATEWAY_URL, LogicalTypeId::VARCHAR,
       "Base URL of the algorithm gateway execute_job posts to",
       Value(DEFAULT_ALGORITHM_GATEWAY_URL), 0, SESSION_OPTION_UNBOUNDED},
      {ALGORITHM_OPTION_TIMEOUT_MS, LogicalTypeId::UBIGINT,
       "Read and write timeout in milliseconds for one algorithm gateway call",
       Value::UBIGINT(DEFAULT_ALGORITHM_TIMEOUT_MS), 1, MAX_ALGORITHM_TIMEOUT_MS},
      {ALGORITHM_OPTION_CONNECT_TIMEOUT_MS, LogicalTypeId::UBIGINT,
       "Connect timeout in milliseconds for one algorithm gateway call",
       Value::UBIGINT(DEFAULT_ALGORITHM_CONNECT_TIMEOUT_MS), 1, MAX_ALGORITHM_CONNECT_TIMEOUT_MS},
      {ALGORITHM_OPTION_BATCH_ROWS, LogicalTypeId::UBIGINT,
       "Input rows one algorithm gateway request carries; the gateway runs one job per request, so "
       "this is also how many job runs one query costs",
       Value::UBIGINT(DEFAULT_ALGORITHM_BATCH_ROWS), 1, MAX_ALGORITHM_BATCH_ROWS},
  }};
  ;
  return spec;
}

struct AlgorithmGatewayConfig {
  string base_url;
  idx_t timeout_ms = DEFAULT_ALGORITHM_TIMEOUT_MS;
  idx_t connect_timeout_ms = DEFAULT_ALGORITHM_CONNECT_TIMEOUT_MS;
};

void RegisterAlgorithmOptions(DatabaseInstance& instance);

string GetAlgorithmGatewayUrl(ClientContext& context);

idx_t GetAlgorithmTimeoutMs(ClientContext& context);

idx_t GetAlgorithmConnectTimeoutMs(ClientContext& context);

AlgorithmGatewayConfig ResolveAlgorithmGatewayConfig(ClientContext& context);

idx_t GetAlgorithmBatchRows(ClientContext& context);

}
