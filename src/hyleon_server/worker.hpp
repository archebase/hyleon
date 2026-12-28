#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "hyleon_server/serverless_config.hpp"
#include "hyleon_server/task_handler.hpp"
#include "hyleon_server/task_store.hpp"

namespace hyleon::worker {

class Worker {
public:
  Worker(WorkerConfig config, std::string pod_name,
         std::unique_ptr<TaskHandler> handler = MakeDefaultTaskHandler());
  void Run();

private:
  WorkerConfig config_;
  std::string pod_name_;
  std::unique_ptr<TaskHandler> handler_;
};

}
