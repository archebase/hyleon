#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>

#include "hyleon/server/pod_client.hpp"
#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/task_store.hpp"
#include "hyleon/server/worker_pod_template.hpp"

namespace hyleon::server {

class ServerlessCoordinator {
public:
  ServerlessCoordinator(CoordinatorConfig config, ServerlessTaskStore& store,
                        ServerlessPodClient& pod_client, ServerlessWorkerPodTemplate pod_template);
  ~ServerlessCoordinator();
  ServerlessCoordinator(const ServerlessCoordinator&) = delete;
  ServerlessCoordinator& operator=(const ServerlessCoordinator&) = delete;
  ServerlessCoordinator(ServerlessCoordinator&&) = delete;
  ServerlessCoordinator& operator=(ServerlessCoordinator&&) = delete;

  void Start();
  void Stop();

private:
  void RunReconcileLoop();
  void Reconcile();

  CoordinatorConfig config_;
  ServerlessTaskStore& store_;
  ServerlessPodClient& pod_client_;
  ServerlessWorkerPodTemplate pod_template_;
  std::atomic<bool> stopped_{false};
  std::thread reconcile_thread_;
};

}
