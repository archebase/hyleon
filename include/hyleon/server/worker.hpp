#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/task_handler.hpp"
#include "hyleon/server/task_store.hpp"

namespace hyleon::server {

class ServerlessWorker {
public:
  ServerlessWorker(WorkerConfig config, std::string pod_name,
                   std::unique_ptr<ServerlessTaskHandler> handler = MakeDefaultTaskHandler());
  void Run();

private:
  WorkerConfig config_;
  std::string pod_name_;
  std::unique_ptr<ServerlessTaskHandler> handler_;
};

}
