#include "hyleon/server/dag_worker.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "duckdb/main/connection.hpp"
#include "hyleon/dag/operator.hpp"
#include "hyleon/dag/v1/plan.pb.h"
#include "hyleon/server/exchange_service.hpp"
#include "hyleon/sql/operators/exchange_operators.hpp"

namespace hyleon::server {
namespace {

hyleon::dag::v1::TaskResult ExecuteTask(const hyleon::dag::v1::TaskPayload& payload,
                                        duckdb::Connection& connection,
                                        hyleon::dag::ExchangeRuntime& exchange,
                                        const std::string& worker_id, const std::string& pod_ip,
                                        uint32_t exchange_port) {
  hyleon::dag::v1::TaskResult result;
  result.set_task_id(payload.task_id());
  if (!payload.has_operator_dag() ||
      payload.operator_dag().root_operator_id().empty()) {
    result.set_ok(false);
    result.set_error_sqlstate("XX000");
    result.set_error_message("task payload has no operator DAG");
    return result;
  }
  hyleon::dag::OperatorExecution context;
  context.payload = &payload;
  context.connection = &connection;
  context.exchange = &exchange;
  context.worker_id = worker_id;
  context.pod_ip = pod_ip;
  context.exchange_port = exchange_port;
  context.cancelled = []() { return false; };
  const hyleon::dag::OperatorOutput output =
      hyleon::dag::ExecuteOperatorDag(payload.operator_dag(), context);
  result.set_ok(output.ok);
  if (!output.ok) {
    result.set_error_sqlstate(output.error_sqlstate.empty() ? "XX000" : output.error_sqlstate);
    result.set_error_message(output.error_message);
  }
  result.set_metrics_json(output.metrics_json);
  result.set_result_uri(output.result_uri);
  result.set_rows_processed(output.rows_processed);
  result.set_bytes_written(output.bytes_written);
  for (const auto& endpoint : output.output_endpoints) {
    *result.add_output_endpoints() = endpoint;
  }
  return result;
}

}

DagWorker::DagWorker(WorkerConfig config, std::string pod_name, std::string pod_ip,
                     ConnectionFactory connection_factory)
    : config_(std::move(config)),
      pod_name_(std::move(pod_name)),
      pod_ip_(std::move(pod_ip)),
      connection_factory_(std::move(connection_factory)) {}

void DagWorker::Run() {
  DagStore store(config_.metadata_dsn);
  store.Initialize();
  hyleon::sql::RegisterExchangeOperators();
  ExchangeServer exchange(pod_ip_);
  exchange.Start();
  std::cerr << "hyleon-worker: pod=" << pod_name_ << " exchange=" << pod_ip_ << ':'
            << exchange.Port() << " operators=";
  const auto operators = hyleon::dag::RegisteredOperators();
  for (std::size_t i = 0; i < operators.size(); ++i) {
    if (i != 0) std::cerr << ',';
    std::cerr << operators[i];
  }
  std::cerr << '\n';

  const int lease_seconds =
      std::max<int>(60, static_cast<int>(config_.task_timeout_ms / 1000) + 30);
  auto idle_since = std::chrono::steady_clock::now();
  while (true) {
    std::optional<DagTaskRecord> task;
    try {
      task = store.ClaimTask(pod_name_, lease_seconds);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-worker: claim error: " << error.what() << '\n';
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      continue;
    }
    if (!task.has_value()) {
      const auto idle_for = std::chrono::steady_clock::now() - idle_since;
      if (idle_for >= std::chrono::milliseconds(config_.idle_timeout_ms)) {
        std::cerr << "hyleon-worker: idle timeout, exiting pod " << pod_name_ << '\n';
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    idle_since = std::chrono::steady_clock::now();
    hyleon::dag::v1::TaskPayload payload;
    hyleon::dag::v1::TaskResult result;
    if (!payload.ParseFromString(task->payload_proto)) {
      result.set_task_id(task->task_id);
      result.set_ok(false);
      result.set_error_sqlstate("XX000");
      result.set_error_message("invalid task payload protobuf");
    } else {
      payload.set_attempt(static_cast<uint32_t>(task->attempt));
      std::cerr << "hyleon-worker: running query=" << task->query_id
                << " plan=" << task->plan_id << " stage=" << task->stage_id
                << " task=" << task->task_id << " operator=" << task->operator_name
                << " attempt=" << task->attempt << '\n';
      try {
        std::unique_ptr<duckdb::Connection> connection = connection_factory_();
        if (!connection) {
          throw std::runtime_error("worker connection factory returned null");
        }
        connection->BeginTransaction();
        result = ExecuteTask(payload, *connection, exchange, pod_name_, pod_ip_, exchange.Port());
        if (result.ok()) {
          connection->Commit();
        } else {
          connection->Rollback();
        }
      } catch (const std::exception& error) {
        result.set_task_id(task->task_id);
        result.set_ok(false);
        result.set_error_sqlstate("XX000");
        result.set_error_message(error.what());
      }
    }
    try {
      const bool committed = store.CommitTaskResult(*task, result);
      if (!committed) {
        std::cerr << "hyleon-worker: stale or cancelled query=" << task->query_id
                  << " plan=" << task->plan_id << " stage=" << task->stage_id
                  << " task=" << task->task_id << '\n';
      }
      std::cerr << "hyleon-worker: finished query=" << task->query_id
                << " plan=" << task->plan_id << " stage=" << task->stage_id
                << " task=" << task->task_id << " ok=" << (result.ok() ? "true" : "false");
      if (!result.ok()) std::cerr << " error=" << result.error_message();
      std::cerr << '\n';
    } catch (const std::exception& error) {
      std::cerr << "hyleon-worker: commit error query=" << task->query_id
                << " plan=" << task->plan_id << " stage=" << task->stage_id
                << " task=" << task->task_id << ": " << error.what() << '\n';
    }
  }
  exchange.Stop();
}

}  // namespace hyleon::server
