#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>

#include "worker/config.hpp"
#include "worker/worker.hpp"

namespace {

std::string PodName(const hyleon::worker::WorkerConfig& config) {
  if (!config.pod_name.empty()) {
    return config.pod_name;
  }
  std::ifstream hostname("/etc/hostname");
  std::string name;
  std::getline(hostname, name);
  return name.empty() ? "hyleon-worker" : name;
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
      throw std::runtime_error("usage: hyleon-worker --config <file>");
    }
    const hyleon::worker::WorkerConfig config = hyleon::worker::LoadWorkerConfig(config_path);
    hyleon::worker::Worker worker(config, PodName(config));
    worker.Run();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "hyleon-worker: " << error.what() << "\n";
    return 1;
  }
}
