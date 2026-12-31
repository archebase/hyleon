#include "hyleon/server/worker.hpp"
#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/task_handler.hpp"
#include "hyleon/server/task_store.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hyleon::server {

namespace {

std::atomic<bool>& StopFlag() {
  static std::atomic<bool> stop{false};
  return stop;
}

void HandleSignal(int signal) {
  (void)signal;
  StopFlag().store(true);
}

ServerlessTaskResult ExecuteWithTimeout(const WorkerConfig& config, ServerlessTaskHandler& handler,
                                        const ::hyleon::server::ServerlessTaskRecord& task) {
  std::atomic<bool> cancelled{false};
  std::atomic<bool> timed_out{false};
  std::atomic<bool> finished{false};
  std::mutex mutex;
  std::condition_variable condition;
  std::thread watchdog([&]() {
    std::unique_lock lock(mutex);
    if (!condition.wait_for(lock, std::chrono::milliseconds(config.task_timeout_ms),
                            [&]() { return finished.load(); })) {
      timed_out.store(true);
      cancelled.store(true);
    }
  });
  ServerlessTaskResult result = handler.Execute(task, [&]() { return cancelled.load(); });
  {
    const std::lock_guard lock(mutex);
    finished.store(true);
  }
  condition.notify_all();
  watchdog.join();
  if (timed_out.load()) {
    result.state = ::hyleon::server::ServerlessTaskState::Failed;
    result.result_uri.clear();
    result.error_message = "task timeout";
  }
  return result;
}

}

ServerlessWorker::ServerlessWorker(WorkerConfig config, std::string pod_name,
                                   std::unique_ptr<ServerlessTaskHandler> handler)
    : config_(std::move(config)), pod_name_(std::move(pod_name)), handler_(std::move(handler)) {}

void ServerlessWorker::Run() {
  ::hyleon::server::ServerlessTaskStore store(config_.metadata_dsn);
  store.Initialize();
  (void)std::signal(SIGINT, HandleSignal);
  (void)std::signal(SIGTERM, HandleSignal);
  auto idle_since = std::chrono::steady_clock::now();
  while (!StopFlag().load()) {
    std::vector<::hyleon::server::ServerlessTaskRecord> tasks;
    try {
      tasks = store.ClaimQueuedTasks(static_cast<int>(config_.batch_size), pod_name_);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-worker: claim error: " << error.what() << '\n';
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      continue;
    }
    if (tasks.empty()) {
      const auto idle_for = std::chrono::steady_clock::now() - idle_since;
      if (StopFlag().load() || idle_for >= std::chrono::milliseconds(config_.idle_timeout_ms)) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    idle_since = std::chrono::steady_clock::now();
    for (const auto& task : tasks) {
      const ServerlessTaskResult result = ExecuteWithTimeout(config_, *handler_, task);
      while (true) {
        try {
          if (!store.CommitTaskResult(task.task_id, task.attempt, pod_name_, result.state,
                                      result.result_uri, result.error_message)) {
            std::cerr << "hyleon-worker: stale or cancelled task " << task.task_id << '\n';
          }
          break;
        } catch (const std::exception& error) {
          std::cerr << "hyleon-worker: finish error for " << task.task_id << ": " << error.what()
                    << '\n';
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
      }
    }
    idle_since = std::chrono::steady_clock::now();
  }
}

}
