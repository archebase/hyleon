#include "hyleon_server/maintenance_controller.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "hyleon_server/maintenance_plan.hpp"
#include "pgwire/errors.hpp"

namespace hyleon::maintenance {

namespace {

std::string NewPlanId() {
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

std::string JsonQuote(std::string_view value) {
  std::string out = "\"";
  for (const char character : value) {
    switch (character) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(character);
        break;
    }
  }
  out.push_back('"');
  return out;
}

std::string OutputPrefixRoot(const std::string& configured) {
  if (configured.empty()) {
    throw std::runtime_error("serverless coordinator output_prefix_root is empty");
  }
  std::filesystem::path root(configured);
  if (!root.is_absolute()) {
    throw std::runtime_error("serverless coordinator output_prefix_root must be an absolute path");
  }
  std::string text = root.lexically_normal().string();
  while (text.size() > 1 && text.back() == '/') {
    text.pop_back();
  }
  return text;
}

std::string TasksJson(const std::vector<coordinator::PlanTaskRecord>& tasks) {
  std::string json = "{\"tasks\":[";
  for (std::size_t index = 0; index < tasks.size(); index++) {
    if (index > 0) {
      json += ",";
    }
    json += "{\"task_id\":" + JsonQuote(tasks[index].task_id) +
            ",\"task_type\":" + JsonQuote(tasks[index].task_type) +
            ",\"statement\":" + JsonQuote(tasks[index].payload) + "}";
  }
  json += "]}";
  return json;
}

}

MaintenanceController::MaintenanceController(const ServerConfig& config,
                                             const server::EngineRuntime& runtime,
                                             coordinator::TaskStore* store,
                                             coordinator::Coordinator* coordinator,
                                             std::string output_prefix_root,
                                             int64_t plan_timeout_ms)
    : config_(config),
      runtime_(runtime),
      store_(store),
      coordinator_(coordinator),
      output_prefix_root_(std::move(output_prefix_root)),
      plan_timeout_ms_(plan_timeout_ms),
      enabled_(config.serverless.enabled) {}

MaintenancePlanResult MaintenanceController::Plan(std::string_view sql,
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
  MaintenancePlanSpec spec = BuildMaintenancePlan(*classification, tables);

  coordinator::MaintenancePlanRecord record;
  record.plan_id = NewPlanId();
  record.operation = std::string(OperationName(spec.operation));
  record.statement = spec.statement;
  record.state = "PLANNED";
  const std::string root = OutputPrefixRoot(output_prefix_root_);
  for (std::size_t index = 0; index < spec.tasks.size(); index++) {
    coordinator::PlanTaskRecord task;
    task.task_id = record.plan_id + "-" + std::to_string(index);
    task.task_type = spec.tasks[index].task_type;
    task.payload = spec.tasks[index].statement;
    task.output_prefix = root + "/" + record.plan_id + "/" + task.task_id + "/";
    record.tasks.push_back(std::move(task));
  }
  store_->CreatePlan(record);

  MaintenancePlanResult result;
  result.plan_id = record.plan_id;
  result.operation = record.operation;
  result.statement = record.statement;
  result.task_count = static_cast<int64_t>(record.tasks.size());
  result.tasks_json = TasksJson(record.tasks);
  result.state = record.state;
  return result;
}

MaintenanceExecuteResult MaintenanceController::Execute(std::string_view plan_id_view) {
  if (!enabled_) {
    throw std::runtime_error(
        "serverless is disabled: set [serverless] enabled = true to execute maintenance plans");
  }
  if (store_ == nullptr || coordinator_ == nullptr) {
    throw std::runtime_error("serverless maintenance controller is not configured");
  }
  const std::string plan_id(plan_id_view);
  if (plan_id.empty()) {
    throw std::runtime_error("maintenance execution requires a plan id");
  }
  std::string error;
  if (!store_->StartPlanExecution(plan_id, error)) {
    throw std::runtime_error(error);
  }
  coordinator_->ReconcileNow();

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(plan_timeout_ms_);
  MaintenanceExecuteResult result;
  result.plan_id = plan_id;
  while (true) {
    const std::vector<coordinator::PlanTaskStatus> statuses = store_->ListPlanTaskStatuses(plan_id);
    int64_t active = 0;
    int64_t failed = 0;
    std::string first_error;
    for (const coordinator::PlanTaskStatus& status : statuses) {
      if (status.state == "QUEUED" || status.state == "RUNNING") {
        active++;
      } else if (status.state == "FAILED" || status.state == "CANCELLED") {
        failed++;
        if (first_error.empty() && !status.error_message.empty()) {
          first_error = status.error_message;
        }
      }
    }
    result.task_count = static_cast<int64_t>(statuses.size());
    result.failed_tasks = failed;
    if (active == 0) {
      result.state = failed == 0 ? "SUCCEEDED" : "FAILED";
      result.error_message = first_error;
      for (const coordinator::PlanTaskStatus& status : statuses) {
        if (!status.result_text.empty()) {
          result.task_results.push_back(status.result_text);
        }
      }
      store_->SetPlanState(plan_id, result.state);
      return result;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      result.state = "FAILED";
      result.error_message = "maintenance plan timed out after " + std::to_string(plan_timeout_ms_) +
                             " ms";
      store_->SetPlanState(plan_id, result.state);
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}
