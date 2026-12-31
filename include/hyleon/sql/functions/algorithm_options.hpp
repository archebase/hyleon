#pragma once

#include <array>

#include "duckdb.hpp"
#include "hyleon/extension/session_option.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::DatabaseInstance;
using duckdb::LogicalTypeId;
using duckdb::Value;
using hyleon::extension::kSessionOptionUnbounded;
using hyleon::extension::SessionOptionSpec;
using std::string;

static constexpr const char* kAlgorithmOptionGatewayUrl = "algorithm_gateway_url";
static constexpr const char* kAlgorithmOptionTimeoutMs = "algorithm_timeout_ms";
static constexpr const char* kAlgorithmOptionConnectTimeoutMs = "algorithm_connect_timeout_ms";
static constexpr const char* kAlgorithmOptionBatchRows = "algorithm_batch_rows";
static constexpr const char* kDefaultAlgorithmGatewayUrl = "http://127.0.0.1:8090";
static constexpr idx_t kDefaultAlgorithmTimeoutMs = 3600000;
static constexpr idx_t kMaxAlgorithmTimeoutMs = 86400000;
static constexpr idx_t kDefaultAlgorithmConnectTimeoutMs = 30000;
static constexpr idx_t kMaxAlgorithmConnectTimeoutMs = 86400000;
static constexpr idx_t kDefaultAlgorithmBatchRows = 512;
static constexpr idx_t kMaxAlgorithmBatchRows = 65536;

inline const std::array<SessionOptionSpec, 4>& ALGORITHM_OPTIONS() {
  static const std::array<SessionOptionSpec, 4> spec = {{
      {kAlgorithmOptionGatewayUrl, LogicalTypeId::VARCHAR,
       "Base URL of the algorithm gateway execute_job posts to", Value(kDefaultAlgorithmGatewayUrl),
       0, kSessionOptionUnbounded},
      {kAlgorithmOptionTimeoutMs, LogicalTypeId::UBIGINT,
       "Read and write timeout in milliseconds for one algorithm gateway call",
       Value::UBIGINT(kDefaultAlgorithmTimeoutMs), 1, kMaxAlgorithmTimeoutMs},
      {kAlgorithmOptionConnectTimeoutMs, LogicalTypeId::UBIGINT,
       "Connect timeout in milliseconds for one algorithm gateway call",
       Value::UBIGINT(kDefaultAlgorithmConnectTimeoutMs), 1, kMaxAlgorithmConnectTimeoutMs},
      {kAlgorithmOptionBatchRows, LogicalTypeId::UBIGINT,
       "Input rows one algorithm gateway request carries; the gateway runs one job per request, so "
       "this is also how many job runs one query costs",
       Value::UBIGINT(kDefaultAlgorithmBatchRows), 1, kMaxAlgorithmBatchRows},
  }};
  ;
  return spec;
}

struct AlgorithmGatewayConfig {
  string base_url;
  idx_t timeout_ms = kDefaultAlgorithmTimeoutMs;
  idx_t connect_timeout_ms = kDefaultAlgorithmConnectTimeoutMs;
};

void RegisterAlgorithmOptions(DatabaseInstance& instance);

string GetAlgorithmGatewayUrl(ClientContext& context);

idx_t GetAlgorithmTimeoutMs(ClientContext& context);

idx_t GetAlgorithmConnectTimeoutMs(ClientContext& context);

AlgorithmGatewayConfig ResolveAlgorithmGatewayConfig(ClientContext& context);

idx_t GetAlgorithmBatchRows(ClientContext& context);

}
