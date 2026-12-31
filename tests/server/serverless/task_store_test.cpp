#include "hyleon/server/task_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "catch.hpp"
#include "hyleon/testing/test_config.hpp"

using namespace ::hyleon::server;

namespace {

const char* TestEnvironment(const char* name) {
  return std::getenv(name);
}

std::optional<std::string> TaskStoreTestDsn() {
  auto dsn = ::hyleon::testing::TestConfigString("metadata", "dsn");
  if (dsn && !dsn->empty()) {
    return dsn;
  }
  const char* const environment = TestEnvironment("HYLEON_METADATA_TEST_DSN");
  if (environment != nullptr && *environment != '\0') {
    return std::string(environment);
  }
  return dsn;
}

bool TaskStoreTestRequiresPostgres() {
  if (const auto required = ::hyleon::testing::TestConfigBool("metadata", "require_postgres")) {
    return *required;
  }
  const char* const environment = TestEnvironment("HYLEON_METADATA_TEST_REQUIRE_POSTGRES");
  return environment != nullptr && std::string_view(environment) == "1";
}

const ServerlessTaskRecord* FindTask(const std::vector<ServerlessTaskRecord>& tasks,
                                     const std::string& task_id) {
  const auto found =
      std::find_if(tasks.begin(), tasks.end(),
                   [&](const ServerlessTaskRecord& task) { return task.task_id == task_id; });
  return found == tasks.end() ? nullptr : &*found;
}

}

TEST_CASE("the PostgreSQL task store keeps task state across its lifecycle", "[task_store]") {
  const std::optional<std::string> dsn = TaskStoreTestDsn();
  if (!dsn.has_value() || dsn->empty()) {
    if (TaskStoreTestRequiresPostgres()) {
      FAIL("the postgres task store was required but metadata.dsn is not set");
    }
    WARN("set metadata.dsn in test-config.toml to exercise the postgres task store");
    return;
  }
  ServerlessTaskStore store(*dsn);
  store.Initialize();
  const std::string suffix =
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  ServerlessTaskRecord task;
  task.task_id = "task-store-" + suffix;
  task.task_type = "echo";
  task.payload = std::string("a\0b", 3);
  task.output_prefix = "s3://bucket/prefix";
  task.state = ServerlessTaskState::Queued;
  task.attempt = 1;
  store.CreateTask(task);
  auto loaded = store.GetTask(task.task_id);
  REQUIRE((loaded.has_value()));
  REQUIRE((loaded->task_id == task.task_id));
  REQUIRE((loaded->task_type == "echo"));
  REQUIRE((loaded->payload == task.payload));
  REQUIRE((loaded->output_prefix == task.output_prefix));
  REQUIRE((loaded->state == ServerlessTaskState::Queued));
  REQUIRE((loaded->attempt == 1));
  REQUIRE((loaded->worker_pod.empty()));
  REQUIRE((store.CountQueuedTasks() >= 1));
  auto claimed = store.ClaimQueuedTasks(100, "worker-a");
  const ServerlessTaskRecord* running = FindTask(claimed, task.task_id);
  REQUIRE((running != nullptr));
  REQUIRE((running->state == ServerlessTaskState::Running));
  REQUIRE((running->worker_pod == "worker-a"));
  auto running_tasks = store.ListRunningTasks();
  REQUIRE((FindTask(running_tasks, task.task_id) != nullptr));
  REQUIRE_FALSE(store.CommitTaskResult(task.task_id, 2, "worker-a", ServerlessTaskState::Succeeded,
                                       "s3://result", ""));
  REQUIRE_FALSE(store.CommitTaskResult(task.task_id, 1, "worker-b", ServerlessTaskState::Succeeded,
                                       "s3://result", ""));
  REQUIRE(store.CommitTaskResult(task.task_id, 1, "worker-a", ServerlessTaskState::Succeeded,
                                 "s3://result", ""));
  loaded = store.GetTask(task.task_id);
  REQUIRE((loaded.has_value()));
  REQUIRE((loaded->state == ServerlessTaskState::Succeeded));
  REQUIRE((loaded->result_uri == "s3://result"));
  REQUIRE((loaded->error_message.empty()));
  REQUIRE((loaded->worker_pod.empty()));
  REQUIRE_THROWS_AS(store.CreateTask(task), ServerlessTaskStoreError);
  REQUIRE(store.GetTask(task.task_id).has_value());
  ServerlessTaskRecord second = task;
  second.task_id = "task-store-second-" + suffix;
  second.task_type = "sleep";
  second.payload = "0";
  store.CreateTask(second);
  claimed = store.ClaimQueuedTasks(100, "worker-b");
  REQUIRE((FindTask(claimed, second.task_id) != nullptr));
  REQUIRE(store.RequeueTask(second.task_id, 1, "worker-b"));
  loaded = store.GetTask(second.task_id);
  REQUIRE((loaded.has_value()));
  REQUIRE((loaded->state == ServerlessTaskState::Queued));
  REQUIRE((loaded->attempt == 2));
  REQUIRE((loaded->worker_pod.empty()));
  claimed = store.ClaimQueuedTasks(100, "worker-c");
  REQUIRE((FindTask(claimed, second.task_id) != nullptr));
  auto cancelled = store.CancelTask(second.task_id, "stop");
  REQUIRE((cancelled.has_value()));
  REQUIRE((cancelled->state == ServerlessTaskState::Cancelled));
  REQUIRE((cancelled->error_message == "stop"));
  REQUIRE((cancelled->worker_pod.empty()));
  REQUIRE_FALSE(store.CancelTask(second.task_id, "again").has_value());
  REQUIRE_FALSE(store.CommitTaskResult(second.task_id, 2, "worker-c", ServerlessTaskState::Failed,
                                       "", "failed"));
}
