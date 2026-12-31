#include "hyleon/server/coordinator.hpp"
#include "hyleon/server/pod_client.hpp"
#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/task_store.hpp"
#include "hyleon/server/worker_pod_template.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hyleon::server {

namespace {

bool IsLive(const std::string& phase) {
  return phase == "Pending" || phase == "Running";
}

}

ServerlessCoordinator::ServerlessCoordinator(CoordinatorConfig config, ServerlessTaskStore& store,
                                             ServerlessPodClient& pod_client,
                                             ServerlessWorkerPodTemplate pod_template)
    : config_(std::move(config)),
      store_(store),
      pod_client_(pod_client),
      pod_template_(std::move(pod_template)) {}

ServerlessCoordinator::~ServerlessCoordinator() {
  Stop();
}

void ServerlessCoordinator::Start() {
  if (reconcile_thread_.joinable()) {
    return;
  }
  stopped_.store(false);
  reconcile_thread_ = std::thread([this]() { RunReconcileLoop(); });
}

void ServerlessCoordinator::Stop() {
  stopped_.store(true);
  if (reconcile_thread_.joinable()) {
    reconcile_thread_.join();
  }
}

void ServerlessCoordinator::Reconcile() {
  const std::vector<WorkerPodInfo> pods = pod_client_.ListWorkerPods();
  std::set<std::string> live;
  std::set<std::string> all_names;
  std::vector<std::string> dead;
  for (const WorkerPodInfo& pod : pods) {
    all_names.insert(pod.name);
    if (IsLive(pod.phase)) {
      live.insert(pod.name);
    } else {
      dead.push_back(pod.name);
    }
  }

  for (const ServerlessTaskRecord& task : store_.ListRunningTasks()) {
    if (!task.worker_pod.empty() && live.find(task.worker_pod) != live.end()) {
      continue;
    }
    try {
      if (!store_.RequeueTask(task.task_id, task.attempt, task.worker_pod)) {
        std::cerr << "hyleon-coordinator: task changed before requeue " << task.task_id << '\n';
      }
    } catch (const std::exception& error) {
      std::cerr << "hyleon-coordinator: requeue " << task.task_id << ": " << error.what() << '\n';
    }
  }

  for (const std::string& name : dead) {
    try {
      pod_client_.DeleteWorkerPod(name);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-coordinator: delete dead ServerlessWorker Pod " << name << ": "
                << error.what() << '\n';
    }
  }

  const int64_t queued = store_.CountQueuedTasks();
  if (queued <= 0) {
    return;
  }
  const int64_t desired = std::min<int64_t>(config_.max_worker_pods,
                                            (queued + config_.batch_size - 1) / config_.batch_size);
  auto live_count = static_cast<int64_t>(live.size());
  for (int64_t slot = 0; slot < config_.max_worker_pods && live_count < desired; ++slot) {
    const std::string pod_name = WorkerPodName(static_cast<int>(slot));
    if (all_names.find(pod_name) != all_names.end()) {
      continue;
    }
    try {
      pod_client_.CreateWorkerPod(pod_name, pod_template_);
      all_names.insert(pod_name);
      ++live_count;
    } catch (const std::exception& error) {
      std::cerr << "hyleon-coordinator: create ServerlessWorker Pod " << pod_name << ": "
                << error.what() << '\n';
    }
  }
}

void ServerlessCoordinator::RunReconcileLoop() {
  while (!stopped_.load()) {
    try {
      Reconcile();
    } catch (const std::exception& error) {
      std::cerr << "hyleon-coordinator: reconcile error: " << error.what() << '\n';
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(config_.reconcile_interval_ms));
  }
}

}
