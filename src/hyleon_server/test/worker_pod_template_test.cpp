#include "hyleon_server/worker_pod_template.hpp"
#include "hyleon_server/task_store.hpp"

#include <filesystem>
#include <fstream>
#include <string>

#include "catch.hpp"

namespace {

std::string WriteTemplate(const std::string& text) {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-pod-template-test";
  std::filesystem::create_directories(directory);
  const auto path = directory / "worker-template.json";
  std::ofstream file(path);
  file << text;
  return path.string();
}

}

TEST_CASE("Worker pod names are deterministic slots", "[coordinator]") {
  REQUIRE((hyleon::coordinator::WorkerPodName(0) == "hyleon-worker-0"));
  REQUIRE((hyleon::coordinator::WorkerPodName(7) == "hyleon-worker-7"));
}

TEST_CASE("Worker pod template renders worker name", "[coordinator]") {
  const std::string path = WriteTemplate(R"({
  "apiVersion": "v1",
  "kind": "Pod",
  "metadata": {
    "name": "{{WORKER_POD_NAME}}",
    "labels": {"app": "hyleon-worker"}
  },
  "spec": {
    "hostname": "{{WORKER_POD_NAME}}",
    "containers": [{
      "name": "worker",
      "image": "hyleon-server:test",
      "args": ["--role", "worker", "--config", "/etc/hyleon.toml"]
    }]
  }
})");
  const hyleon::coordinator::WorkerPodTemplate pod_template =
      hyleon::coordinator::WorkerPodTemplate::Load(path);
  const std::string rendered = pod_template.Render("hyleon-worker-2");
  REQUIRE((rendered.find("hyleon-worker-2") != std::string::npos));
  REQUIRE((rendered.find("\"--role\", \"worker\"") != std::string::npos));
  REQUIRE((rendered.find("{{") == std::string::npos));
}

TEST_CASE("Task state names round-trip", "[coordinator]") {
  for (const auto state :
       {hyleon::coordinator::TaskState::Queued, hyleon::coordinator::TaskState::Running,
        hyleon::coordinator::TaskState::Succeeded, hyleon::coordinator::TaskState::Failed,
        hyleon::coordinator::TaskState::Cancelled}) {
    const auto parsed =
        hyleon::coordinator::ParseTaskState(hyleon::coordinator::TaskStateName(state));
    REQUIRE(parsed.has_value());
    if (!parsed.has_value()) {
      continue;
    }
    REQUIRE((parsed.value() == state));
  }
  REQUIRE_FALSE(hyleon::coordinator::ParseTaskState("UNKNOWN").has_value());
}