#include "hyleon/sql/operators/exchange_operators.hpp"

#include "hyleon/dag/operator.hpp"

#include <string>
#include <utility>
#include <vector>

namespace hyleon::sql {
namespace {

const hyleon::dag::v1::ExchangeSpec* FindOutputExchange(
    const hyleon::dag::v1::TaskPayload& payload) {
  for (const auto& exchange : payload.output_exchanges()) {
    if (exchange.kind() != hyleon::dag::v1::EXCHANGE_KIND_LOCAL) return &exchange;
  }
  return nullptr;
}

hyleon::dag::OperatorOutput ExchangeWriter(
    const hyleon::dag::OperatorExecution& context,
    const std::vector<hyleon::dag::OperatorOutput>& children) {
  hyleon::dag::OperatorOutput output;
  if (context.payload == nullptr || context.exchange == nullptr) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "ExchangeWriter requires task payload and exchange runtime";
    return output;
  }
  const auto* exchange = FindOutputExchange(*context.payload);
  if (exchange == nullptr) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "ExchangeWriter has no output exchange";
    return output;
  }
  std::vector<hyleon::dag::ArrowIpcBatch> batches;
  for (const auto& child : children) {
    output.rows_processed += child.rows_processed;
    output.bytes_written += child.bytes_written;
    if (!child.metrics_json.empty()) output.metrics_json = child.metrics_json;
    if (!child.result_uri.empty()) output.result_uri = child.result_uri;
    for (const auto& batch : child.batches) batches.push_back(batch);
  }
  if (batches.empty()) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "ExchangeWriter received no input Arrow IPC record batch";
    return output;
  }
  const uint32_t attempt = context.payload->attempt();
  const uint64_t lease_epoch = attempt;
  hyleon::dag::v1::ExchangeEndpoint endpoint;
  std::string error;
  if (!context.exchange->Publish(exchange->exchange_id(), context.payload->task_id(), attempt,
                                 lease_epoch, batches, 600, endpoint, error)) {
    output.ok = false;
    output.error_sqlstate = "08006";
    output.error_message = "ExchangeWriter failed for " + exchange->exchange_id() + ": " + error;
    return output;
  }
  output.output_endpoints.push_back(std::move(endpoint));
  output.result_uri = "exchange://" + exchange->exchange_id() + "/" + context.payload->task_id();
  return output;
}

}  // namespace

void RegisterExchangeOperators() {
  hyleon::dag::RegisterOperator("ExchangeWriter", ExchangeWriter);
  RegisterExchangeReaderOperator();
}

}  // namespace hyleon::sql
