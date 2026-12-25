#include "worker/config.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "catch.hpp"

namespace {

std::string WriteConfig(const std::string& text) {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-worker-config-test";
  std::filesystem::create_directories(directory);
  const auto path = directory / "worker.toml";
  std::ofstream file(path);
  file << text;
  return path.string();
}

}

TEST_CASE("Worker config loads metadata dsn and batch settings", "[worker]") {
  const hyleon::worker::WorkerConfig config = hyleon::worker::LoadWorkerConfig(WriteConfig(R"(
[worker]
pod_name = "hyleon-worker-0"
batch_size = 8
task_timeout_ms = 1500
idle_timeout_ms = 5000
[metadata]
dsn = "postgresql://hyleon@localhost/hyleon"
)"));
  REQUIRE((config.metadata_dsn == "postgresql://hyleon@localhost/hyleon"));
  REQUIRE((config.pod_name == "hyleon-worker-0"));
  REQUIRE((config.batch_size == 8));
  REQUIRE((config.task_timeout_ms == 1500));
  REQUIRE((config.idle_timeout_ms == 5000));
}

TEST_CASE("Worker config rejects a missing metadata dsn", "[worker]") {
  REQUIRE_THROWS_AS(hyleon::worker::LoadWorkerConfig(WriteConfig("[worker]\n")),
                    std::runtime_error);
  REQUIRE_THROWS_AS(hyleon::worker::LoadWorkerConfig(WriteConfig(R"(
[worker]
batch_size = 0
[metadata]
dsn = "postgresql://hyleon@localhost/hyleon"
)")),
                    std::runtime_error);
}
