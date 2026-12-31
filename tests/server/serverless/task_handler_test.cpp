#include "hyleon/server/task_handler.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "catch.hpp"
#include "hyleon/server/task_store.hpp"

using namespace ::hyleon::server;

namespace {

std::string ReadFile(const std::string& path) {
  std::ifstream input(path);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

}

TEST_CASE("Echo task writes payload and returns result URI", "[worker]") {
  ::hyleon::server::ServerlessTaskRecord task;
  task.task_id = "task-1";
  task.task_type = "echo";
  task.payload = "hello serverless";
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-worker-task-test";
  std::filesystem::remove_all(directory);
  task.output_prefix = directory.string();
  task.attempt = 1;
  auto handler = ::hyleon::server::MakeDefaultTaskHandler();
  const ::hyleon::server::ServerlessTaskResult result =
      handler->Execute(task, []() { return false; });
  REQUIRE((result.state == ::hyleon::server::ServerlessTaskState::Succeeded));
  REQUIRE((result.result_uri == (directory / "result.bin").string()));
  REQUIRE((ReadFile(result.result_uri) == "hello serverless"));
}

TEST_CASE("Unknown task type fails cleanly", "[worker]") {
  ::hyleon::server::ServerlessTaskRecord task;
  task.task_id = "task-2";
  task.task_type = "unknown";
  task.payload = "x";
  task.output_prefix = "/tmp/hyleon-worker-unknown";
  auto handler = ::hyleon::server::MakeDefaultTaskHandler();
  const ::hyleon::server::ServerlessTaskResult result =
      handler->Execute(task, []() { return false; });
  REQUIRE((result.state == ::hyleon::server::ServerlessTaskState::Failed));
  REQUIRE((result.error_message.find("unsupported task_type") != std::string::npos));
}

TEST_CASE("Cancelled sleep returns cancelled", "[worker]") {
  ::hyleon::server::ServerlessTaskRecord task;
  task.task_id = "task-3";
  task.task_type = "sleep";
  task.payload = "5000";
  task.output_prefix = "/tmp/hyleon-worker-sleep";
  auto handler = ::hyleon::server::MakeDefaultTaskHandler();
  int checks = 0;
  const ::hyleon::server::ServerlessTaskResult result =
      handler->Execute(task, [&]() { return ++checks > 1; });
  REQUIRE((result.state == ::hyleon::server::ServerlessTaskState::Cancelled));
}
