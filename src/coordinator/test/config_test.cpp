#include "coordinator/config.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "catch.hpp"

namespace {

std::string WriteConfig(const std::string& name, const std::string& text) {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-coordinator-config-test";
  std::filesystem::create_directories(directory);
  const auto path = directory / name;
  std::ofstream file(path);
  file << text;
  return path.string();
}

bool Refused(const std::string& text, std::string& message) {
  try {
    hyleon::coordinator::LoadCoordinatorConfig(WriteConfig("invalid.toml", text));
  } catch (const std::exception& error) {
    message = error.what();
    return true;
  }
  return false;
}

}

TEST_CASE("Coordinator config loads all required sections", "[coordinator]") {
  const std::string path = WriteConfig("valid.toml", R"(
[kubernetes]
kubeconfig = "/tmp/kubeconfig"
namespace = "hyleon-workers"

[metadata]
dsn = "postgresql://hyleon@localhost/hyleon"

[coordinator]
worker_pod_template_file = "/etc/hyleon/worker-pod.json"
output_prefix_root = "/tmp/hyleon-task-output"
max_worker_pods = 4
batch_size = 8
reconcile_interval_ms = 500
)");
  const hyleon::coordinator::CoordinatorConfig config =
      hyleon::coordinator::LoadCoordinatorConfig(path);
  REQUIRE((config.kubeconfig == "/tmp/kubeconfig"));
  REQUIRE((config.worker_namespace == "hyleon-workers"));
  REQUIRE((config.metadata_dsn == "postgresql://hyleon@localhost/hyleon"));
  REQUIRE((config.worker_pod_template_file == "/etc/hyleon/worker-pod.json"));
  REQUIRE((config.output_prefix_root == "/tmp/hyleon-task-output"));
  REQUIRE((config.max_worker_pods == 4));
  REQUIRE((config.batch_size == 8));
  REQUIRE((config.reconcile_interval_ms == 500));
}

TEST_CASE("Coordinator config rejects incomplete or invalid values", "[coordinator]") {
  std::string message;
  REQUIRE(Refused(R"(
[metadata]
dsn = "postgresql://hyleon@localhost/hyleon"
)",
                  message));
  REQUIRE((message.find("worker_pod_template_file") != std::string::npos));
  REQUIRE(Refused(R"(
[metadata]
dsn = "postgresql://hyleon@localhost/hyleon"
[coordinator]
worker_pod_template_file = "/tmp/worker.json"
max_worker_pods = 0
)",
                  message));
  REQUIRE((message.find("positive") != std::string::npos));
  REQUIRE(Refused(R"(
[metadata]
dsn = "postgresql://hyleon@localhost/hyleon"
[coordinator]
worker_pod_template_file = "/tmp/worker.json"
batch_size = 0
)",
                  message));
  REQUIRE((message.find("positive") != std::string::npos));
}
