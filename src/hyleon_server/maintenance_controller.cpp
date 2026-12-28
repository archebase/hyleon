#include "hyleon_server/maintenance_controller.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "hyleon_server/maintenance_plan.hpp"
#include "pgwire/errors.hpp"

namespace hyleon::maintenance {

namespace {

std::string NewExecutionId() {
  std::random_device device;
  std::mt19937_64 generator(device());
  static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string id;
  id.reserve(32);
  for (int word = 0; word < 2; ++word) {
    std::uint64_t value = generator();
    for (int nibble = 0; nibble < 16; ++nibble) {
      id.push_back(kHex.at(static_cast<std::size_t>(value & 0x0fU)));
      value >>= 4U;
    }
  }
  return id;
}

}

MaintenanceController::MaintenanceController(const ServerConfig& config,
                                             const server::EngineRuntime& runtime,
                                             coordinator::TaskStore* store,
                                             coordinator::Coordinator* coordinator,
                                             int64_t plan_timeout_ms)
    : config_(config),
      runtime_(runtime),
      store_(store),
      coordinator_(coordinator),
      plan_timeout_ms_(plan_timeout_ms),
      enabled_(config.serverless.enabled) {}

MaintenancePlan MaintenanceController::Plan(std::string_view sql,
                                            std::string_view default_catalog) {
  if (!enabled_) {
    throw std::runtime_error(
        "serverless is disabled: set [serverless] enabled = true to plan maintenance operations");
  }
  if (store_ == nullptr) {
    throw std::runtime_error("serverless maintenance store is not configured");
  }
  const auto classification = ClassifyMaintenanceStatement(sql);
  if (!classification.has_value()) {
    throw std::runtime_error(
        "maintenance planning accepts CREATE INDEX, DROP INDEX, ALTER TABLE, OPTIMIZE, VACUUM, "
        "ANALYZE TABLE, PURGE or RESTORE");
  }
  const std::string catalog =
      default_catalog.empty() ? config_.wire.catalog : std::string(default_catalog);
  try {
    const auto connection = server::OpenSessionConnection(runtime_, config_, default_catalog);
    const auto prepared = connection->Prepare(classification->statement);
    if (pgwire::Failed(prepared.get())) {
      throw std::runtime_error(pgwire::DescribeFailure(prepared.get()).message);
    }
  } catch (const std::exception& error) {
    throw std::runtime_error("invalid maintenance statement: " + std::string(error.what()));
  }

  std::vector<std::string> tables;
  if (classification->all_tables) {
    if (runtime_.store == nullptr) {
      throw std::runtime_error("serverless metadata store is not configured");
    }
    tables = server::ListRegisteredTables(*runtime_.store, catalog);
  }
  const MaintenancePlanSpec spec = BuildMaintenancePlan(*classification, tables);
  return MaintenancePlan{spec.statements};
}

MaintenanceExecuteResult MaintenanceController::Execute(const MaintenancePlan& plan) {
  if (!enabled_) {
    throw std::runtime_error(
        "serverless is disabled: set [serverless] enabled = true to execute maintenance plans");
  }
  if (store_ == nullptr || coordinator_ == nullptr) {
    throw std::runtime_error("serverless maintenance controller is not configured");
  }
  MaintenanceExecuteResult result;
  if (plan.statements.empty()) {
    return result;
  }

  const std::string execution_id = NewExecutionId();
  std::vector<coordinator::TaskRecord> tasks;
  std::vector<std::string> task_ids;
  tasks.reserve(plan.statements.size());
  task_ids.reserve(plan.statements.size());
  for (std::size_t index = 0; index < plan.statements.size(); index++) {
    coordinator::TaskRecord task;
    task.task_id = execution_id + "-" + std::to_string(index);
    task.task_type = std::string(kMaintenanceTaskType);
    task.payload = plan.statements[index];
    task.state = coordinator::TaskState::Queued;
    task.attempt = 1;
    task_ids.push_back(task.task_id);
    tasks.push_back(std::move(task));
  }
  store_->CreateTasks(tasks);
  coordinator_->ReconcileNow();

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(plan_timeout_ms_);
  while (true) {
    const std::vector<coordinator::TaskStatus> statuses = store_->ListTaskStatuses(task_ids);
    std::unordered_map<std::string, coordinator::TaskStatus> by_id;
    by_id.reserve(statuses.size());
    for (const coordinator::TaskStatus& status : statuses) {
      by_id.emplace(status.task_id, status);
    }
    int64_t active = 0;
    int64_t failed = 0;
    std::string first_error;
    std::vector<std::string> task_results;
    task_results.reserve(task_ids.size());
    for (const std::string& task_id : task_ids) {
      const auto entry = by_id.find(task_id);
      if (entry == by_id.end()) {
        active++;
        continue;
      }
      const coordinator::TaskStatus& status = entry->second;
      if (status.state == coordinator::TaskState::Queued ||
          status.state == coordinator::TaskState::Running) {
        active++;
        continue;
      }
      if (status.state == coordinator::TaskState::Failed ||
          status.state == coordinator::TaskState::Cancelled) {
        failed++;
        if (first_error.empty() && !status.error_message.empty()) {
          first_error = status.error_message;
        }
        continue;
      }
      if (!status.result_text.empty()) {
        task_results.push_back(status.result_text);
      }
    }
    if (active == 0) {
      result.ok = failed == 0;
      result.error_message = first_error;
      result.task_results = std::move(task_results);
      return result;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      result.ok = false;
      result.error_message =
          "maintenance execution timed out after " + std::to_string(plan_timeout_ms_) + " ms";
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}
