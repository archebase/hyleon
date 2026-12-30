#pragma once

#include <cstdint>
#include <string>

namespace hyleon::serverless {

struct CoordinatorConfig {
  std::string kubeconfig;
  std::string api_server = "https://kubernetes.default.svc";
  std::string worker_namespace = "hyleon-workers";
  std::string worker_pod_template_file;
  int64_t max_worker_pods = 8;
  int64_t batch_size = 16;
  int64_t reconcile_interval_ms = 1000;
  int64_t plan_timeout_ms = 3600000;
};

}

namespace hyleon::serverless {

struct WorkerConfig {
  std::string metadata_dsn;
  std::string pod_name;
  int64_t batch_size = 16;
  int64_t task_timeout_ms = 3600000;
  int64_t idle_timeout_ms = 300000;
};

}
