#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "hyleon/serverless/serverless_config.hpp"
#include "hyleon/serverless/task_handler.hpp"
#include "hyleon/serverless/task_store.hpp"

namespace hyleon::serverless {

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
