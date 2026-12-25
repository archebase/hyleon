#include "coordinator/config.hpp"

#include <stdexcept>
#include <string_view>
#include <toml++/toml.hpp>

namespace hyleon::coordinator {

namespace {

std::string RequiredString(const toml::table& table, std::string_view section,
                           std::string_view key) {
  const auto* node = table[section][key].node();
  if (node == nullptr || !node->is_string()) {
    throw std::runtime_error(std::string("missing string config [") + std::string(section) + "] " +
                             std::string(key));
  }
  return node->value<std::string>().value_or("");
}

std::string OptionalString(const toml::table& table, std::string_view section, std::string_view key,
                           std::string fallback) {
  const auto* node = table[section][key].node();
  if (node == nullptr) {
    return fallback;
  }
  if (!node->is_string()) {
    throw std::runtime_error(std::string("config [") + std::string(section) + "] " +
                             std::string(key) + " must be a string");
  }
  return node->value<std::string>().value_or(fallback);
}

int64_t OptionalPositiveInt(const toml::table& table, std::string_view section,
                            std::string_view key, int64_t fallback) {
  const auto* node = table[section][key].node();
  if (node == nullptr) {
    return fallback;
  }
  if (!node->is_integer()) {
    throw std::runtime_error(std::string("config [") + std::string(section) + "] " +
                             std::string(key) + " must be an integer");
  }
  const int64_t value = node->value<int64_t>().value_or(0);
  if (value <= 0) {
    throw std::runtime_error(std::string("config [") + std::string(section) + "] " +
                             std::string(key) + " must be positive");
  }
  return value;
}

}

CoordinatorConfig LoadCoordinatorConfig(const std::string& path) {
  toml::table table;
  try {
    table = toml::parse_file(path);
  } catch (const toml::parse_error& error) {
    throw std::runtime_error("cannot parse config " + path + ": " +
                             std::string(error.description()));
  }
  CoordinatorConfig config;
  config.kubeconfig = OptionalString(table, "kubernetes", "kubeconfig", "");
  config.api_server =
      OptionalString(table, "kubernetes", "api_server", "https://kubernetes.default.svc");
  config.worker_namespace = OptionalString(table, "kubernetes", "namespace", "hyleon-workers");
  config.metadata_dsn = RequiredString(table, "metadata", "dsn");
  config.worker_pod_template_file =
      RequiredString(table, "coordinator", "worker_pod_template_file");
  config.output_prefix_root =
      OptionalString(table, "coordinator", "output_prefix_root", "/tmp/hyleon-tasks");
  config.max_worker_pods = OptionalPositiveInt(table, "coordinator", "max_worker_pods", 8);
  config.batch_size = OptionalPositiveInt(table, "coordinator", "batch_size", 16);
  config.reconcile_interval_ms =
      OptionalPositiveInt(table, "coordinator", "reconcile_interval_ms", 1000);
  if (config.worker_namespace.empty() || config.metadata_dsn.empty() ||
      config.worker_pod_template_file.empty()) {
    throw std::runtime_error("coordinator config has empty required values");
  }
  return config;
}

}
