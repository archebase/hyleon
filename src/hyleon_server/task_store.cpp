#include "hyleon_server/task_store.hpp"

#include <libpq-fe.h>

#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "task_store_migrations.hpp"
#include "task_store_queries.hpp"

namespace hyleon::coordinator {

namespace {

namespace sql = hyleon::coordinator::sql;

std::string HexEncode(std::string_view bytes) {
  static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string encoded = "\\x";
  encoded.reserve(2 + bytes.size() * 2);
  for (const unsigned char byte : bytes) {
    encoded.push_back(kHex.at(static_cast<std::size_t>(byte >> 4U)));
    encoded.push_back(kHex.at(static_cast<std::size_t>(byte & 0x0fU)));
  }
  return encoded;
}

int HexValue(char value) {
  if (value >= '0' && value <= '9') {
    return value - '0';
  }
  if (value >= 'a' && value <= 'f') {
    return value - 'a' + 10;
  }
  if (value >= 'A' && value <= 'F') {
    return value - 'A' + 10;
  }
  return -1;
}

std::string HexDecode(std::string_view value) {
  if (value.starts_with("\\x")) {
    value.remove_prefix(2);
  }
  std::string decoded;
  if (value.size() % 2 != 0) {
    throw TaskStoreError("invalid bytea value");
  }
  decoded.reserve(value.size() / 2);
  for (std::size_t index = 0; index < value.size(); index += 2) {
    const int high = HexValue(value[index]);
    const int low = HexValue(value[index + 1]);
    if (high < 0 || low < 0) {
      throw TaskStoreError("invalid bytea value");
    }
    decoded.push_back(static_cast<char>((static_cast<unsigned int>(high) << 4U) |
                                        static_cast<unsigned int>(low)));
  }
  return decoded;
}

std::string Column(const PGresult* result, int row, const char* name) {
  const int column = PQfnumber(result, name);
  if (column < 0) {
    throw TaskStoreError(std::string("missing column ") + name);
  }
  return {PQgetvalue(result, row, column)};
}

bool IsNull(const PGresult* result, int row, const char* name) {
  const int column = PQfnumber(result, name);
  if (column < 0) {
    throw TaskStoreError(std::string("missing column ") + name);
  }
  return PQgetisnull(result, row, column) == 1;
}

TaskState ReadState(const PGresult* result, int row) {
  const auto state = ParseTaskState(Column(result, row, "state"));
  if (!state.has_value()) {
    throw TaskStoreError("invalid task state in hyleon_task");
  }
  return *state;
}

TaskRecord ReadTask(const PGresult* result, int row) {
  TaskRecord task;
  task.task_id = Column(result, row, "task_id");
  task.task_type = Column(result, row, "task_type");
  task.payload = HexDecode(PQgetvalue(result, row, PQfnumber(result, "payload")));
  task.state = ReadState(result, row);
  task.error_message =
      IsNull(result, row, "error_message") ? "" : Column(result, row, "error_message");
  task.attempt = std::stoi(Column(result, row, "attempt"));
  task.worker_pod = IsNull(result, row, "worker_pod") ? "" : Column(result, row, "worker_pod");
  return task;
}

TaskStatus ReadTaskStatus(const PGresult* result, int row) {
  TaskStatus status;
  status.task_id = Column(result, row, "task_id");
  status.state = ReadState(result, row);
  status.result_text = IsNull(result, row, "result_text") ? "" : Column(result, row, "result_text");
  status.error_message =
      IsNull(result, row, "error_message") ? "" : Column(result, row, "error_message");
  return status;
}

std::string TextArrayLiteral(const std::vector<std::string>& values) {
  std::string literal = "{";
  for (std::size_t index = 0; index < values.size(); index++) {
    if (index > 0) {
      literal.push_back(',');
    }
    literal.push_back('"');
    for (const char character : values[index]) {
      if (character == '"' || character == '\\') {
        literal.push_back('\\');
      }
      literal.push_back(character);
    }
    literal.push_back('"');
  }
  literal.push_back('}');
  return literal;
}

void RequireStatus(const PGresult* result, PGresult* owned, ExecStatusType expected,
                   const std::string& context, pg_conn* connection) {
  if (PQresultStatus(result) != expected) {
    const std::string message = PQerrorMessage(connection);
    PQclear(owned);
    throw TaskStoreError(context + ": " + message);
  }
}

}

std::string_view TaskStateName(TaskState state) {
  switch (state) {
    case TaskState::Queued:
      return "QUEUED";
    case TaskState::Running:
      return "RUNNING";
    case TaskState::Succeeded:
      return "SUCCEEDED";
    case TaskState::Failed:
      return "FAILED";
    case TaskState::Cancelled:
      return "CANCELLED";
  }
  return "UNKNOWN";
}

std::optional<TaskState> ParseTaskState(std::string_view name) {
  if (name == "QUEUED") {
    return TaskState::Queued;
  }
  if (name == "RUNNING") {
    return TaskState::Running;
  }
  if (name == "SUCCEEDED") {
    return TaskState::Succeeded;
  }
  if (name == "FAILED") {
    return TaskState::Failed;
  }
  if (name == "CANCELLED") {
    return TaskState::Cancelled;
  }
  return std::nullopt;
}

TaskStore::TaskStore(std::string dsn) : dsn_(std::move(dsn)) {}

TaskStore::~TaskStore() {
  if (connection_ != nullptr) {
    PQfinish(connection_);
  }
}

void TaskStore::Connect() {
  if (connection_ != nullptr) {
    PQfinish(connection_);
    connection_ = nullptr;
  }
  connection_ = PQconnectdb(dsn_.c_str());
  if (connection_ == nullptr || PQstatus(connection_) != CONNECTION_OK) {
    const std::string message =
        connection_ != nullptr ? PQerrorMessage(connection_) : "PQconnectdb returned null";
    if (connection_ != nullptr) {
      PQfinish(connection_);
      connection_ = nullptr;
    }
    throw TaskStoreError("cannot connect to metadata PostgreSQL: " + message);
  }
}

void TaskStore::EnsureConnected() {
  if (connection_ == nullptr || PQstatus(connection_) != CONNECTION_OK) {
    Connect();
  }
}

void TaskStore::Initialize() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const begin = PQexec(connection_, sql::kBeginTransaction);
  RequireStatus(begin, begin, PGRES_COMMAND_OK, "cannot begin task store migration", connection_);
  PQclear(begin);
  const auto rollback = [this]() {
    PGresult* const result = PQexec(connection_, sql::kRollbackTransaction);
    PQclear(result);
  };
  try {
    PGresult* const locked = PQexec(connection_, sql::kLockTaskStoreMigrations);
    RequireStatus(locked, locked, PGRES_TUPLES_OK, "cannot lock task store migrations",
                  connection_);
    PQclear(locked);
    PGresult* const created = PQexec(connection_, sql::kCreateTaskStoreVersion);
    RequireStatus(created, created, PGRES_COMMAND_OK, "cannot create task store version table",
                  connection_);
    PQclear(created);
    PGresult* const selected = PQexec(connection_, sql::kSelectTaskStoreVersion);
    RequireStatus(selected, selected, PGRES_TUPLES_OK, "cannot read task store schema version",
                  connection_);
    int64_t current_version = std::stoll(Column(selected, 0, "version"));
    PQclear(selected);
    for (std::size_t index = 0; index < kTaskStoreMigrationCount; index++) {
      const TaskStoreMigration& migration = kTaskStoreMigrations[index];
      if (migration.version <= current_version) {
        continue;
      }
      PGresult* const applied = PQexec(connection_, migration.sql);
      const ExecStatusType status = PQresultStatus(applied);
      if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        const std::string message = "cannot apply task store migration " +
                                    std::string(migration.name) + ": " +
                                    PQerrorMessage(connection_);
        PQclear(applied);
        throw TaskStoreError(message);
      }
      PQclear(applied);
      const std::string version = std::to_string(migration.version);
      const std::array<const char*, 1> values = {version.c_str()};
      PGresult* const recorded = PQexecParams(connection_, sql::kInsertTaskStoreVersion, 1, nullptr,
                                              values.data(), nullptr, nullptr, 0);
      RequireStatus(recorded, recorded, PGRES_COMMAND_OK, "cannot record task store schema version",
                    connection_);
      PQclear(recorded);
      current_version = migration.version;
    }
    PGresult* const committed = PQexec(connection_, sql::kCommitTransaction);
    RequireStatus(committed, committed, PGRES_COMMAND_OK, "cannot commit task store migrations",
                  connection_);
    PQclear(committed);
  } catch (...) {
    rollback();
    throw;
  }
}

void TaskStore::CreateTasks(const std::vector<TaskRecord>& tasks) {
  if (tasks.empty()) {
    return;
  }
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const begin = PQexec(connection_, sql::kBeginTransaction);
  RequireStatus(begin, begin, PGRES_COMMAND_OK, "cannot begin task creation", connection_);
  PQclear(begin);
  const auto rollback = [this]() {
    PGresult* const result = PQexec(connection_, sql::kRollbackTransaction);
    PQclear(result);
  };
  try {
    for (const TaskRecord& task : tasks) {
      const std::string payload = HexEncode(task.payload);
      const std::string state(TaskStateName(task.state));
      const std::string attempt = std::to_string(task.attempt);
      const char* const error = task.error_message.empty() ? nullptr : task.error_message.c_str();
      const char* const owner = task.worker_pod.empty() ? nullptr : task.worker_pod.c_str();
      const std::array<const char*, 7> values = {task.task_id.c_str(),
                                                 task.task_type.c_str(),
                                                 payload.c_str(),
                                                 state.c_str(),
                                                 error,
                                                 attempt.c_str(),
                                                 owner};
      PGresult* const inserted = PQexecParams(connection_, sql::kInsertTask, 7, nullptr,
                                              values.data(), nullptr, nullptr, 0);
      RequireStatus(inserted, inserted, PGRES_COMMAND_OK, "cannot create task", connection_);
      PQclear(inserted);
    }
    PGresult* const committed = PQexec(connection_, sql::kCommitTransaction);
    RequireStatus(committed, committed, PGRES_COMMAND_OK, "cannot commit task creation",
                  connection_);
    PQclear(committed);
  } catch (...) {
    rollback();
    throw;
  }
}

int64_t TaskStore::CountQueuedTasks() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const result = PQexec(connection_, sql::kCountQueuedTasks);
  RequireStatus(result, result, PGRES_TUPLES_OK, "cannot count queued tasks", connection_);
  const int64_t count = std::stoll(Column(result, 0, "count"));
  PQclear(result);
  return count;
}

std::vector<TaskRecord> TaskStore::ListRunningTasks() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const result = PQexec(connection_, sql::kListRunningTasks);
  RequireStatus(result, result, PGRES_TUPLES_OK, "cannot list running tasks", connection_);
  std::vector<TaskRecord> tasks;
  tasks.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    tasks.push_back(ReadTask(result, row));
  }
  PQclear(result);
  return tasks;
}

std::vector<TaskRecord> TaskStore::ClaimQueuedTasks(int limit, const std::string& worker_pod) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string limit_text = std::to_string(limit);
  const std::array<const char*, 2> values = {limit_text.c_str(), worker_pod.c_str()};
  PGresult* const result = PQexecParams(connection_, sql::kClaimQueuedTasks, 2, nullptr,
                                        values.data(), nullptr, nullptr, 0);
  RequireStatus(result, result, PGRES_TUPLES_OK, "cannot claim queued tasks", connection_);
  std::vector<TaskRecord> tasks;
  tasks.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    tasks.push_back(ReadTask(result, row));
  }
  PQclear(result);
  return tasks;
}

bool TaskStore::CommitTaskResult(const std::string& task_id, int attempt,
                                 const std::string& worker_pod, TaskState state,
                                 const std::string& result_text, const std::string& error_message) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string attempt_text = std::to_string(attempt);
  const std::string state_text(TaskStateName(state));
  const std::array<const char*, 6> values = {state_text.c_str(),    result_text.c_str(),
                                             error_message.c_str(), task_id.c_str(),
                                             attempt_text.c_str(),  worker_pod.c_str()};
  PGresult* const result = PQexecParams(connection_, sql::kCommitTaskResult, 6, nullptr,
                                        values.data(), nullptr, nullptr, 0);
  RequireStatus(result, result, PGRES_COMMAND_OK, "cannot finish task", connection_);
  const int rows = std::stoi(PQcmdTuples(result));
  PQclear(result);
  return rows == 1;
}

bool TaskStore::RequeueTask(const std::string& task_id, int attempt,
                            const std::string& worker_pod) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string attempt_text = std::to_string(attempt);
  const std::array<const char*, 3> values = {task_id.c_str(), attempt_text.c_str(),
                                             worker_pod.c_str()};
  PGresult* const result =
      PQexecParams(connection_, sql::kRequeueTask, 3, nullptr, values.data(), nullptr, nullptr, 0);
  RequireStatus(result, result, PGRES_COMMAND_OK, "cannot requeue task", connection_);
  const int rows = std::stoi(PQcmdTuples(result));
  PQclear(result);
  return rows == 1;
}

std::vector<TaskStatus> TaskStore::ListTaskStatuses(const std::vector<std::string>& task_ids) {
  std::vector<TaskStatus> statuses;
  if (task_ids.empty()) {
    return statuses;
  }
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string literal = TextArrayLiteral(task_ids);
  const std::array<const char*, 1> values = {literal.c_str()};
  PGresult* const result = PQexecParams(connection_, sql::kListTaskStatuses, 1, nullptr,
                                        values.data(), nullptr, nullptr, 0);
  RequireStatus(result, result, PGRES_TUPLES_OK, "cannot read task statuses", connection_);
  statuses.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    statuses.push_back(ReadTaskStatus(result, row));
  }
  PQclear(result);
  return statuses;
}

}
