#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "coordinator/task_store.hpp"
#include "worker/config.hpp"
#include "worker/task_handler.hpp"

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
