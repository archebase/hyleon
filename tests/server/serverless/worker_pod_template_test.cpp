#include "hyleon/server/worker_pod_template.hpp"
#include "hyleon/server/task_store.hpp"

#include <filesystem>
#include <fstream>
#include <string>

#include "catch.hpp"

using namespace ::hyleon::server;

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

TEST_CASE("ServerlessWorker pod names are deterministic slots", "[coordinator]") {
  REQUIRE((::hyleon::server::WorkerPodName(0) == "hyleon-worker-0"));
  REQUIRE((::hyleon::server::WorkerPodName(7) == "hyleon-worker-7"));
}

TEST_CASE("ServerlessWorker pod template renders worker name", "[coordinator]") {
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
      "image": "hyleon-worker:test"
    }]
  }
})");
  const ::hyleon::server::ServerlessWorkerPodTemplate pod_template =
      ::hyleon::server::ServerlessWorkerPodTemplate::Load(path);
  const std::string rendered = pod_template.Render("hyleon-worker-2");
  REQUIRE((rendered.find("hyleon-worker-2") != std::string::npos));
  REQUIRE((rendered.find("{{") == std::string::npos));
}

TEST_CASE("Task state names round-trip", "[coordinator]") {
  for (const auto state : {::hyleon::server::ServerlessTaskState::Queued,
                           ::hyleon::server::ServerlessTaskState::Running,
                           ::hyleon::server::ServerlessTaskState::Succeeded,
                           ::hyleon::server::ServerlessTaskState::Failed,
                           ::hyleon::server::ServerlessTaskState::Cancelled}) {
    const auto parsed = ::hyleon::server::ParseTaskState(::hyleon::server::TaskStateName(state));
    REQUIRE(parsed.has_value());
    if (!parsed.has_value()) {
      continue;
    }
    REQUIRE((parsed.value() == state));
  }
  REQUIRE_FALSE(::hyleon::server::ParseTaskState("UNKNOWN").has_value());
}
