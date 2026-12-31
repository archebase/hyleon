#include "hyleon/server/task_store.hpp"

#include <libpq-fe.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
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

std::string QuoteConninfoValue(std::string_view value) {
  std::string quoted = "'";
  for (const char character : value) {
    if (character == '\'' || character == '\\') {
      quoted.push_back('\\');
    }
    quoted.push_back(character);
  }
  quoted.push_back('\'');
  return quoted;
}

std::string WithSearchPath(const std::string& dsn, const std::string& schema) {
  char* error = nullptr;
  PQconninfoOption* parsed = PQconninfoParse(dsn.c_str(), &error);
  if (parsed == nullptr) {
    const std::string message = error != nullptr ? error : "unknown error";
    if (error != nullptr) {
      PQfreemem(error);
    }
    throw std::runtime_error("cannot parse the PostgreSQL test DSN: " + message);
  }
  std::string rewritten;
  std::string existing_options;
  for (PQconninfoOption* option = parsed; option->keyword != nullptr; ++option) {
    if (option->val == nullptr) {
      continue;
    }
    if (std::strcmp(option->keyword, "options") == 0) {
      existing_options = option->val;
      continue;
    }
    rewritten += option->keyword;
    rewritten += '=';
    rewritten += QuoteConninfoValue(option->val);
    rewritten += ' ';
  }
  PQconninfoFree(parsed);
  if (!existing_options.empty()) {
    existing_options += ' ';
  }
  existing_options += "-c search_path=" + schema;
  rewritten += "options=";
  rewritten += QuoteConninfoValue(existing_options);
  return rewritten;
}

class TaskStoreSchema {
public:
  TaskStoreSchema(const std::string& dsn, std::string schema)
      : dsn_(dsn), schema_(std::move(schema)), task_dsn_(WithSearchPath(dsn_, schema_)) {
    Execute("CREATE SCHEMA " + schema_);
  }

  ~TaskStoreSchema() {
    try {
      Execute("DROP SCHEMA " + schema_ + " CASCADE");
    } catch (...) {
    }
  }

  TaskStoreSchema(const TaskStoreSchema&) = delete;
  TaskStoreSchema& operator=(const TaskStoreSchema&) = delete;

  [[nodiscard]] const std::string& Dsn() const {
    return task_dsn_;
  }

private:
  void Execute(const std::string& sql) const {
    PGconn* connection = PQconnectdb(dsn_.c_str());
    if (connection == nullptr || PQstatus(connection) != CONNECTION_OK) {
      const std::string message =
          connection != nullptr ? PQerrorMessage(connection) : "PQconnectdb returned null";
      if (connection != nullptr) {
        PQfinish(connection);
      }
      throw std::runtime_error("cannot connect to the PostgreSQL test database: " + message);
    }
    PGresult* result = PQexec(connection, sql.c_str());
    const bool ok = result != nullptr && PQresultStatus(result) == PGRES_COMMAND_OK;
    const std::string message = ok ? std::string() : std::string(PQerrorMessage(connection));
    if (result != nullptr) {
      PQclear(result);
    }
    PQfinish(connection);
    if (!ok) {
      throw std::runtime_error("cannot prepare the task store test schema: " + message);
    }
  }

  std::string dsn_;
  std::string schema_;
  std::string task_dsn_;
};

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
  const std::string suffix =
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  TaskStoreSchema schema(*dsn, "task_store_test_" + suffix);
  ServerlessTaskStore store(schema.Dsn());
  store.Initialize();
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
