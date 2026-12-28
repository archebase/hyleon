#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "coordinator/config.hpp"
#include "coordinator/pod_client.hpp"
#include "coordinator/task_store.hpp"
#include "coordinator/worker_pod_template.hpp"

namespace hyleon::coordinator {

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
  void ReconcileNow();

private:
  void RunReconcileLoop();
  void Reconcile();

  CoordinatorConfig config_;
  TaskStore& store_;
  PodClient& pod_client_;
  WorkerPodTemplate pod_template_;
  std::atomic<bool> stopped_{false};
  std::mutex reconcile_mutex_;
  std::thread reconcile_thread_;
};

}
