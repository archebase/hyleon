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
  Worker(std::string metadata_dsn, WorkerConfig config, std::string pod_name,
         std::unique_ptr<TaskHandler> handler = MakeDefaultTaskHandler());
  void Run();

private:
  std::string metadata_dsn_;
  WorkerConfig config_;
  std::string pod_name_;
  std::unique_ptr<TaskHandler> handler_;
};

}