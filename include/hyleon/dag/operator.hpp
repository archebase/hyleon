#pragma once

#include <functional>
#include <string>
#include <vector>

#include "hyleon/dag/exchange.hpp"
#include "hyleon/dag/v1/plan.pb.h"

namespace duckdb {
class Connection;
}

namespace hyleon::dag {

using CancellationFn = std::function<bool()>;

struct OperatorExecution {
  const v1::TaskPayload* payload = nullptr;
  duckdb::Connection* connection = nullptr;
  ExchangeRuntime* exchange = nullptr;
  std::string worker_id;
  std::string pod_ip;
  uint32_t exchange_port = 0;
  CancellationFn cancelled;
};

struct OperatorOutput {
  bool ok = true;
  std::string error_sqlstate;
  std::string error_message;
  std::string metrics_json;
  std::string result_uri;
  int64_t rows_processed = 0;
  int64_t bytes_written = 0;
  std::vector<ArrowIpcBatch> batches;
  std::vector<v1::ExchangeEndpoint> output_endpoints;
};

using OperatorHandler =
    std::function<OperatorOutput(const OperatorExecution&, const std::vector<OperatorOutput>&)>;

void RegisterOperator(const std::string& name, OperatorHandler handler);
OperatorHandler FindOperator(const std::string& name);
std::vector<std::string> RegisteredOperators();

// Executes the stage operator DAG from its root, post-order. Children produce
// inputs for their parent; the root result becomes the task result.
OperatorOutput ExecuteOperatorDag(const v1::OperatorDag& dag, const OperatorExecution& context);

}  // namespace hyleon::dag
