#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "coordinator/coordinator.hpp"
#include "coordinator/task_store.hpp"
#include "hyleon_server/config.hpp"
#include "hyleon_server/engine.hpp"

namespace hyleon::maintenance {

struct MaintenancePlanResult {
  std::string plan_id;
  std::string operation;
  std::string statement;
  int64_t task_count = 0;
  std::string tasks_json;
  std::string state;
};

struct MaintenanceExecuteResult {
  std::string plan_id;
  std::string state;
  int64_t task_count = 0;
  int64_t failed_tasks = 0;
  std::string error_message;
  std::vector<std::string> task_results;
};

class MaintenanceController {
public:
  MaintenanceController(const ServerConfig& config, const server::EngineRuntime& runtime,
                        coordinator::TaskStore* store, coordinator::Coordinator* coordinator,
                        std::string output_prefix_root, int64_t plan_timeout_ms);

  [[nodiscard]] bool Enabled() const {
    return enabled_;
  }

  [[nodiscard]] MaintenancePlanResult Plan(std::string_view sql,
                                             std::string_view default_catalog = {});

  [[nodiscard]] MaintenanceExecuteResult Execute(std::string_view plan_id);

private:
  const ServerConfig& config_;
  const server::EngineRuntime& runtime_;
  coordinator::TaskStore* store_ = nullptr;
  coordinator::Coordinator* coordinator_ = nullptr;
  std::string output_prefix_root_;
  int64_t plan_timeout_ms_ = 3600000;
  bool enabled_ = false;
};

}
