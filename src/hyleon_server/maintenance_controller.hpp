#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon_server/config.hpp"
#include "hyleon_server/coordinator.hpp"
#include "hyleon_server/engine.hpp"
#include "hyleon_server/task_store.hpp"

namespace hyleon::maintenance {

struct MaintenancePlan {
  std::vector<std::string> statements;
};

struct MaintenanceExecuteResult {
  bool ok = true;
  std::string error_message;
  std::vector<std::string> task_results;
};

class MaintenanceController {
public:
  MaintenanceController(const ServerConfig& config, const server::EngineRuntime& runtime,
                        coordinator::TaskStore* store, coordinator::Coordinator* coordinator,
                        int64_t plan_timeout_ms);

  [[nodiscard]] bool Enabled() const {
    return enabled_;
  }

  [[nodiscard]] MaintenancePlan Plan(std::string_view sql, std::string_view default_catalog = {});

  [[nodiscard]] MaintenanceExecuteResult Execute(const MaintenancePlan& plan);

private:
  const ServerConfig& config_;
  const server::EngineRuntime& runtime_;
  coordinator::TaskStore* store_ = nullptr;
  coordinator::Coordinator* coordinator_ = nullptr;
  int64_t plan_timeout_ms_ = 3600000;
  bool enabled_ = false;
};

}
