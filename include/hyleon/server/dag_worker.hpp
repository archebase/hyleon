#pragma once

#include <functional>
#include <memory>
#include <string>

#include "hyleon/server/dag_store.hpp"
#include "hyleon/server/serverless_config.hpp"

namespace duckdb {
class Connection;
}

namespace hyleon::server {

class DagWorker {
public:
  using ConnectionFactory = std::function<std::unique_ptr<duckdb::Connection>()>;

  DagWorker(WorkerConfig config, std::string pod_name, std::string pod_ip,
            ConnectionFactory connection_factory);
  void Run();

private:
  WorkerConfig config_;
  std::string pod_name_;
  std::string pod_ip_;
  ConnectionFactory connection_factory_;
};

}  // namespace hyleon::server
