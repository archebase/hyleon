#pragma once

#include <functional>
#include <memory>
#include <string>

#include "hyleon_server/config.hpp"
#include "hyleon_server/engine.hpp"
#include "hyleon_server/task_handler.hpp"

namespace hyleon::server {

class MaintenanceTaskHandler final : public worker::TaskHandler {
public:
  MaintenanceTaskHandler(const ServerConfig& config, const EngineRuntime& runtime);
  worker::TaskResult Execute(const coordinator::TaskRecord& task,
                             const std::function<bool()>& cancelled) override;

private:
  worker::TaskResult ExecuteMaintenance(const coordinator::TaskRecord& task,
                                        const std::function<bool()>& cancelled);

  const ServerConfig& config_;
  const EngineRuntime& runtime_;
  std::unique_ptr<worker::TaskHandler> fallback_;
};

}