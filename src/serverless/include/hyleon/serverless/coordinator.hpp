#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>

#include "hyleon/serverless/pod_client.hpp"
#include "hyleon/serverless/serverless_config.hpp"
#include "hyleon/serverless/task_store.hpp"
#include "hyleon/serverless/worker_pod_template.hpp"

namespace hyleon::serverless {

class Coordinator {
public:
  Coordinator(CoordinatorConfig config, TaskStore& store, PodClient& pod_client,
              WorkerPodTemplate pod_template);
  ~Coordinator();
  Coordinator(const Coordinator&) = delete;
  Coordinator& operator=(const Coordinator&) = delete;
  Coordinator(Coordinator&&) = delete;
  Coordinator& operator=(Coordinator&&) = delete;

  void Start();
  void Stop();

private:
  void RunReconcileLoop();
  void Reconcile();

  CoordinatorConfig config_;
  TaskStore& store_;
  PodClient& pod_client_;
  WorkerPodTemplate pod_template_;
  std::atomic<bool> stopped_{false};
  std::thread reconcile_thread_;
};

}
