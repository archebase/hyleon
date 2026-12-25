#pragma once

#include <cstdint>
#include <string>

namespace hyleon::coordinator {

struct CoordinatorConfig {
  std::string kubeconfig;
  std::string api_server = "https://kubernetes.default.svc";
  std::string worker_namespace = "hyleon-workers";
  std::string metadata_dsn;
  std::string worker_pod_template_file;
  std::string output_prefix_root = "/tmp/hyleon-tasks";
  int64_t max_worker_pods = 8;
  int64_t batch_size = 16;
  int64_t reconcile_interval_ms = 1000;
};

CoordinatorConfig LoadCoordinatorConfig(const std::string& path);

}
