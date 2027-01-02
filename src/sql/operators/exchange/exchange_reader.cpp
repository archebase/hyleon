#include "hyleon/sql/operators/exchange_operators.hpp"

#include "hyleon/dag/operator.hpp"

#include <string>
#include <utility>
#include <vector>

namespace hyleon::sql {
namespace {

hyleon::dag::OperatorOutput ExchangeReader(
    const hyleon::dag::OperatorExecution& context,
    const std::vector<hyleon::dag::OperatorOutput>& children) {
  (void)children;
  hyleon::dag::OperatorOutput output;
  if (context.payload == nullptr || context.exchange == nullptr) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "ExchangeReader requires task payload and exchange runtime";
    return output;
  }
  if (context.payload->input_endpoints_size() == 0) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "ExchangeReader has no input endpoints";
    return output;
  }
  for (const auto& endpoint : context.payload->input_endpoints()) {
    std::vector<hyleon::dag::ArrowIpcBatch> pulled;
    std::string error;
    if (!context.exchange->Pull(endpoint, 30000, pulled, error)) {
      output.ok = false;
      output.error_sqlstate = "08006";
      output.error_message = "ExchangeReader failed for " + endpoint.exchange_id() + " at " +
                             endpoint.host() + ":" + std::to_string(endpoint.port()) + ": " + error;
      return output;
    }
    for (auto& batch : pulled) output.batches.push_back(std::move(batch));
  }
  if (output.batches.empty()) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "ExchangeReader received no Arrow IPC record batch";
  }
  return output;
}

}  // namespace

void RegisterExchangeReaderOperator() {
  hyleon::dag::RegisterOperator("ExchangeReader", ExchangeReader);
}

}  // namespace hyleon::sql
