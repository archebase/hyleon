#include "hyleon_server/task_handler.hpp"

#include <string>

#include "catch.hpp"

TEST_CASE("Echo task returns its payload", "[worker]") {
  hyleon::coordinator::TaskRecord task;
  task.task_id = "task-1";
  task.task_type = "echo";
  task.payload = "hello serverless";
  task.attempt = 1;
  auto handler = hyleon::worker::MakeDefaultTaskHandler();
  const hyleon::worker::TaskResult result = handler->Execute(task, []() { return false; });
  REQUIRE((result.state == hyleon::coordinator::TaskState::Succeeded));
  REQUIRE((result.result_text == "hello serverless"));
}

TEST_CASE("Unknown task type fails cleanly", "[worker]") {
  hyleon::coordinator::TaskRecord task;
  task.task_id = "task-2";
  task.task_type = "unknown";
  task.payload = "x";
  auto handler = hyleon::worker::MakeDefaultTaskHandler();
  const hyleon::worker::TaskResult result = handler->Execute(task, []() { return false; });
  REQUIRE((result.state == hyleon::coordinator::TaskState::Failed));
  REQUIRE((result.error_message.find("unsupported task_type") != std::string::npos));
}

TEST_CASE("Cancelled sleep returns cancelled", "[worker]") {
  hyleon::coordinator::TaskRecord task;
  task.task_id = "task-3";
  task.task_type = "sleep";
  task.payload = "5000";
  auto handler = hyleon::worker::MakeDefaultTaskHandler();
  int checks = 0;
  const hyleon::worker::TaskResult result = handler->Execute(task, [&]() { return ++checks > 1; });
  REQUIRE((result.state == hyleon::coordinator::TaskState::Cancelled));
}
