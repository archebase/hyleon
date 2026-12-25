#include "worker/config.hpp"

#include <stdexcept>
#include <string_view>
#include <toml++/toml.hpp>

namespace hyleon::worker {

namespace {

int64_t OptionalPositiveInt(const toml::table& table, std::string_view key, int64_t fallback) {
  const auto* node = table["worker"][key].node();
  if (node == nullptr) {
    return fallback;
  }
  if (!node->is_integer()) {
    throw std::runtime_error(std::string("config [worker] ") + std::string(key) +
                             " must be an integer");
  }
  const int64_t value = node->value<int64_t>().value_or(0);
  if (value <= 0) {
    throw std::runtime_error(std::string("config [worker] ") + std::string(key) +
                             " must be positive");
  }
  return value;
}

}

WorkerConfig LoadWorkerConfig(const std::string& path) {
  toml::table table;
  try {
    table = toml::parse_file(path);
  } catch (const toml::parse_error& error) {
    throw std::runtime_error("cannot parse config " + path + ": " +
                             std::string(error.description()));
  }
  WorkerConfig config;
  const auto* dsn = table["metadata"]["dsn"].node();
  if (dsn == nullptr || !dsn->is_string()) {
    throw std::runtime_error("missing string config [metadata] dsn");
  }
  config.metadata_dsn = dsn->value<std::string>().value_or("");
  if (config.metadata_dsn.empty()) {
    throw std::runtime_error("config [metadata] dsn must not be empty");
  }
  if (const auto* pod_name = table["worker"]["pod_name"].node(); pod_name != nullptr) {
    if (!pod_name->is_string()) {
      throw std::runtime_error("config [worker] pod_name must be a string");
    }
    config.pod_name = pod_name->value<std::string>().value_or("");
  }
  config.batch_size = OptionalPositiveInt(table, "batch_size", 16);
  config.task_timeout_ms = OptionalPositiveInt(table, "task_timeout_ms", 30000);
  config.idle_timeout_ms = OptionalPositiveInt(table, "idle_timeout_ms", 300000);
  return config;
}

}
