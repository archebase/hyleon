#include "worker/worker.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace hyleon::worker {

namespace {

std::atomic<bool>& StopFlag() {
  static std::atomic<bool> stop{false};
  return stop;
}

void HandleSignal(int signal) {
  (void)signal;
  StopFlag().store(true);
}

TaskResult ExecuteWithTimeout(const WorkerConfig& config, TaskHandler& handler,
                              const hyleon::coordinator::TaskRecord& task) {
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
  TaskResult result = handler.Execute(task, [&]() { return cancelled.load(); });
  {
    const std::lock_guard lock(mutex);
    finished.store(true);
  }
  condition.notify_all();
  watchdog.join();
  if (timed_out.load()) {
    result.state = hyleon::coordinator::TaskState::Failed;
    result.result_uri.clear();
    result.error_message = "task timeout";
  }
  return result;
}

}

Worker::Worker(std::string metadata_dsn, WorkerConfig config, std::string pod_name,
               std::unique_ptr<TaskHandler> handler)
    : metadata_dsn_(std::move(metadata_dsn)),
      config_(std::move(config)),
      pod_name_(std::move(pod_name)),
      handler_(std::move(handler)) {}

void Worker::Run() {
  hyleon::coordinator::TaskStore store(metadata_dsn_);
  store.Initialize();
  (void)std::signal(SIGINT, HandleSignal);
  (void)std::signal(SIGTERM, HandleSignal);
  auto idle_since = std::chrono::steady_clock::now();
  while (!StopFlag().load()) {
    std::vector<hyleon::coordinator::TaskRecord> tasks;
    try {
      tasks = store.ClaimQueuedTasks(static_cast<int>(config_.batch_size), pod_name_);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-server: worker claim error: " << error.what() << '\n';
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
      const TaskResult result = ExecuteWithTimeout(config_, *handler_, task);
      while (true) {
        try {
          if (!store.CommitTaskResult(task.task_id, task.attempt, pod_name_, result.state,
                                      result.result_uri, result.result_text,
                                      result.error_message)) {
            std::cerr << "hyleon-server: worker stale or cancelled task " << task.task_id << '\n';
          }
          break;
        } catch (const std::exception& error) {
          std::cerr << "hyleon-server: worker finish error for " << task.task_id << ": " << error.what()
                    << '\n';
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
      }
    }
    idle_since = std::chrono::steady_clock::now();
  }
}

}
