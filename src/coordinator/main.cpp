#include <atomic>
#include <chrono>
#include <csignal>
#include <exception>
#include <iostream>
#include <span>
#include <string>
#include <thread>

#include "coordinator/config.hpp"
#include "coordinator/coordinator.hpp"
#include "coordinator/pod_client.hpp"
#include "coordinator/task_store.hpp"
#include "coordinator/worker_pod_template.hpp"

namespace {

volatile std::sig_atomic_t& StopRequested() {
  static volatile std::sig_atomic_t stop = 0;
  return stop;
}

void HandleSignal(int signal) {
  (void)signal;
  StopRequested() = 1;
}

}

int main(int argc, char** argv) {
  try {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    std::string config_path;
    for (std::size_t index = 1; index < args.size(); ++index) {
      const std::string argument = args[index];
      if (argument == "--config" && index + 1 < args.size()) {
        config_path = args[++index];
      }
    }
    if (config_path.empty()) {
      throw std::runtime_error("usage: hyleon-coordinator --config <file>");
    }
    const hyleon::coordinator::CoordinatorConfig config =
        hyleon::coordinator::LoadCoordinatorConfig(config_path);
    hyleon::coordinator::WorkerPodTemplate pod_template =
        hyleon::coordinator::WorkerPodTemplate::Load(config.worker_pod_template_file);
    hyleon::coordinator::TaskStore store(config.metadata_dsn);
    store.Initialize();
    const auto pod_client = hyleon::coordinator::MakeKubernetesPodClient(config);
    hyleon::coordinator::Coordinator coordinator(config, store, *pod_client,
                                                 std::move(pod_template));
    coordinator.Start();

    (void)std::signal(SIGINT, HandleSignal);
    (void)std::signal(SIGTERM, HandleSignal);
    while (StopRequested() == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    coordinator.Stop();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "hyleon-coordinator: " << error.what() << '\n';
    return 1;
  }
}
