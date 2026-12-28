#include "coordinator/task_store.hpp"

#include <libpq-fe.h>

#include <array>
#include <utility>

namespace hyleon::coordinator {

namespace {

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

TaskRecord ReadTask(const PGresult* result, int row) {
  TaskRecord task;
  task.task_id = Column(result, row, "task_id");
  task.task_type = Column(result, row, "task_type");
  task.payload = HexDecode(PQgetvalue(result, row, PQfnumber(result, "payload")));
  task.output_prefix = Column(result, row, "output_prefix");
  const auto state = ParseTaskState(Column(result, row, "state"));
  if (!state.has_value()) {
    throw TaskStoreError("invalid task state in hyleon_task");
  }
  task.state = *state;
  task.result_uri = IsNull(result, row, "result_uri") ? "" : Column(result, row, "result_uri");
  task.error_message =
      IsNull(result, row, "error_message") ? "" : Column(result, row, "error_message");
  task.attempt = std::stoi(Column(result, row, "attempt"));
  task.worker_pod = IsNull(result, row, "worker_pod") ? "" : Column(result, row, "worker_pod");
  return task;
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
  const std::array<const char*, 4> statements = {R"SQL(
CREATE TABLE IF NOT EXISTS hyleon_task (
  task_id TEXT PRIMARY KEY,
  task_type TEXT NOT NULL,
  payload BYTEA NOT NULL,
  output_prefix TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL,
  result_uri TEXT,
  result_text TEXT,
  error_message TEXT,
  attempt INTEGER NOT NULL DEFAULT 1,
  worker_pod TEXT
)
)SQL",
                                                   "ALTER TABLE hyleon_task ADD COLUMN IF NOT EXISTS result_text TEXT",
                                                   R"SQL(
CREATE TABLE IF NOT EXISTS hyleon_plan (
  plan_id TEXT PRIMARY KEY,
  operation TEXT NOT NULL,
  statement TEXT NOT NULL,
  state TEXT NOT NULL
)
)SQL",
                                                   R"SQL(
CREATE TABLE IF NOT EXISTS hyleon_plan_task (
  plan_id TEXT NOT NULL,
  task_id TEXT NOT NULL,
  task_type TEXT NOT NULL,
  payload BYTEA NOT NULL,
  output_prefix TEXT NOT NULL,
  PRIMARY KEY (plan_id, task_id)
)
)SQL"};
  for (const char* const sql : statements) {
    PGresult* const result = PQexec(connection_, sql);
    if (PQresultStatus(result) != PGRES_COMMAND_OK) {
      const std::string message = PQerrorMessage(connection_);
      PQclear(result);
      throw TaskStoreError("cannot initialize serverless tables: " + message);
    }
    PQclear(result);
  }
}

void TaskStore::CreateTask(const TaskRecord& task) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string payload = HexEncode(task.payload);
  const std::string attempt = std::to_string(task.attempt);
  const std::string state(TaskStateName(task.state));
  const char* const owner = task.worker_pod.empty() ? nullptr : task.worker_pod.c_str();
  const std::array<const char*, 9> values = {
      task.task_id.c_str(),       task.task_type.c_str(), payload.c_str(),
      task.output_prefix.c_str(), state.c_str(),          task.result_uri.c_str(),
      task.error_message.c_str(), attempt.c_str(),        owner};
  const char* const sql =
      "INSERT INTO hyleon_task(task_id, task_type, payload, output_prefix, state, result_uri, "
      "error_message, attempt, worker_pod) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)";
  PGresult* const result =
      PQexecParams(connection_, sql, 9, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot create task: " + message);
  }
  PQclear(result);
}

std::optional<TaskRecord> TaskStore::GetTask(const std::string& task_id) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::array<const char*, 1> values = {task_id.c_str()};
  PGresult* const result = PQexecParams(connection_, "SELECT * FROM hyleon_task WHERE task_id=$1",
                                        1, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot read task: " + message);
  }
  std::optional<TaskRecord> task;
  if (PQntuples(result) == 1) {
    task = ReadTask(result, 0);
  }
  PQclear(result);
  return task;
}

int64_t TaskStore::CountQueuedTasks() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const result =
      PQexec(connection_, "SELECT count(*) FROM hyleon_task WHERE state='QUEUED'");
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot count queued tasks: " + message);
  }
  const int64_t count = std::stoll(Column(result, 0, "count"));
  PQclear(result);
  return count;
}

std::vector<TaskRecord> TaskStore::ListRunningTasks() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const result = PQexec(connection_, "SELECT * FROM hyleon_task WHERE state='RUNNING'");
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot list running tasks: " + message);
  }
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
  PGresult* const result =
      PQexecParams(connection_,
                   "WITH picked AS ("
                   "  SELECT task_id FROM hyleon_task WHERE state='QUEUED' ORDER BY task_id "
                   "  FOR UPDATE SKIP LOCKED LIMIT $1::int"
                   ") "
                   "UPDATE hyleon_task AS t SET state='RUNNING', worker_pod=$2 FROM picked "
                   "WHERE t.task_id = picked.task_id AND t.state='QUEUED' RETURNING t.*",
                   2, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot claim queued tasks: " + message);
  }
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
                                 const std::string& result_uri, const std::string& result_text,
                                 const std::string& error_message) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string attempt_text = std::to_string(attempt);
  const std::string state_text(TaskStateName(state));
  const std::array<const char*, 7> values = {state_text.c_str(),   result_uri.c_str(),
                                             result_text.c_str(),  error_message.c_str(),
                                             task_id.c_str(),      attempt_text.c_str(),
                                             worker_pod.c_str()};
  PGresult* const result = PQexecParams(
      connection_,
      "UPDATE hyleon_task SET state=$1, result_uri=$2, result_text=$3, error_message=$4, "
      "worker_pod=NULL WHERE task_id=$5 AND attempt=$6 AND worker_pod=$7 AND state='RUNNING'",
      7, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot finish task: " + message);
  }
  const int rows = std::stoi(PQcmdTuples(result));
  PQclear(result);
  return rows == 1;
}

std::optional<TaskRecord> TaskStore::CancelTask(const std::string& task_id,
                                                const std::string& reason) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::array<const char*, 2> values = {task_id.c_str(), reason.c_str()};
  PGresult* const result =
      PQexecParams(connection_,
                   "UPDATE hyleon_task SET state='CANCELLED', error_message=$2, worker_pod=NULL "
                   "WHERE task_id=$1 AND state IN ('QUEUED','RUNNING') RETURNING *",
                   2, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot cancel task: " + message);
  }
  std::optional<TaskRecord> task;
  if (PQntuples(result) == 1) {
    task = ReadTask(result, 0);
  }
  PQclear(result);
  return task;
}

bool TaskStore::RequeueTask(const std::string& task_id, int attempt,
                            const std::string& worker_pod) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string attempt_text = std::to_string(attempt);
  const std::array<const char*, 3> values = {task_id.c_str(), attempt_text.c_str(),
                                             worker_pod.c_str()};
  const char* const sql =
      worker_pod.empty()
          ? "UPDATE hyleon_task SET state='QUEUED', worker_pod=NULL, "
            "attempt=attempt+1 WHERE task_id=$1 AND attempt=$2 AND worker_pod IS NULL "
            "AND state='RUNNING'"
          : "UPDATE hyleon_task SET state='QUEUED', worker_pod=NULL, "
            "attempt=attempt+1 WHERE task_id=$1 AND attempt=$2 AND worker_pod=$3 "
            "AND state='RUNNING'";
  PGresult* const result = PQexecParams(connection_, sql, worker_pod.empty() ? 2 : 3, nullptr,
                                        values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot requeue task: " + message);
  }
  const int rows = std::stoi(PQcmdTuples(result));
  PQclear(result);
  return rows == 1;
}

void TaskStore::CreatePlan(const MaintenancePlanRecord& plan) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const char* const begin_sql = "BEGIN";
  PGresult* result = PQexec(connection_, begin_sql);
  const bool began = PQresultStatus(result) == PGRES_COMMAND_OK;
  PQclear(result);
  if (!began) {
    throw TaskStoreError("cannot begin plan transaction: " + std::string(PQerrorMessage(connection_)));
  }
  const auto rollback = [this]() {
    PGresult* const rolled_back = PQexec(connection_, "ROLLBACK");
    PQclear(rolled_back);
  };
  {
    const std::array<const char*, 4> values = {
        plan.plan_id.c_str(), plan.operation.c_str(), plan.statement.c_str(), plan.state.c_str()};
    PGresult* const inserted = PQexecParams(
        connection_,
        "INSERT INTO hyleon_plan(plan_id, operation, statement, state) VALUES($1,$2,$3,$4)",
        4, nullptr, values.data(), nullptr, nullptr, 0);
    if (PQresultStatus(inserted) != PGRES_COMMAND_OK) {
      const std::string message = PQerrorMessage(connection_);
      PQclear(inserted);
      rollback();
      throw TaskStoreError("cannot create maintenance plan: " + message);
    }
    PQclear(inserted);
  }
  for (const PlanTaskRecord& task : plan.tasks) {
    const std::string payload = HexEncode(task.payload);
    const std::array<const char*, 5> values = {plan.plan_id.c_str(), task.task_id.c_str(),
                                                task.task_type.c_str(), payload.c_str(),
                                                task.output_prefix.c_str()};
    PGresult* const inserted = PQexecParams(
        connection_,
        "INSERT INTO hyleon_plan_task(plan_id, task_id, task_type, payload, output_prefix) "
        "VALUES($1,$2,$3,$4,$5)",
        5, nullptr, values.data(), nullptr, nullptr, 0);
    if (PQresultStatus(inserted) != PGRES_COMMAND_OK) {
      const std::string message = PQerrorMessage(connection_);
      PQclear(inserted);
      rollback();
      throw TaskStoreError("cannot create maintenance plan task: " + message);
    }
    PQclear(inserted);
  }
  PGresult* const committed = PQexec(connection_, "COMMIT");
  if (PQresultStatus(committed) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(committed);
    rollback();
    throw TaskStoreError("cannot commit maintenance plan: " + message);
  }
  PQclear(committed);
}

std::optional<MaintenancePlanRecord> TaskStore::GetPlan(const std::string& plan_id) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::array<const char*, 1> values = {plan_id.c_str()};
  PGresult* const result = PQexecParams(
      connection_, "SELECT * FROM hyleon_plan WHERE plan_id=$1", 1, nullptr, values.data(), nullptr,
      nullptr, 0);
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot read maintenance plan: " + message);
  }
  std::optional<MaintenancePlanRecord> plan;
  if (PQntuples(result) == 1) {
    MaintenancePlanRecord record;
    record.plan_id = Column(result, 0, "plan_id");
    record.operation = Column(result, 0, "operation");
    record.statement = Column(result, 0, "statement");
    record.state = Column(result, 0, "state");
    plan = std::move(record);
  }
  PQclear(result);
  if (!plan.has_value()) {
    return plan;
  }
  PGresult* const tasks = PQexecParams(
      connection_,
      "SELECT * FROM hyleon_plan_task WHERE plan_id=$1 ORDER BY task_id", 1, nullptr,
      values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(tasks) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(tasks);
    throw TaskStoreError("cannot read maintenance plan tasks: " + message);
  }
  for (int row = 0; row < PQntuples(tasks); ++row) {
    PlanTaskRecord task;
    task.task_id = Column(tasks, row, "task_id");
    task.task_type = Column(tasks, row, "task_type");
    task.payload = HexDecode(PQgetvalue(tasks, row, PQfnumber(tasks, "payload")));
    task.output_prefix = Column(tasks, row, "output_prefix");
    plan->tasks.push_back(std::move(task));
  }
  PQclear(tasks);
  return plan;
}

bool TaskStore::StartPlanExecution(const std::string& plan_id, std::string& error) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const char* const begin_sql = "BEGIN";
  PGresult* result = PQexec(connection_, begin_sql);
  const bool began = PQresultStatus(result) == PGRES_COMMAND_OK;
  PQclear(result);
  if (!began) {
    error = "cannot begin plan execution: " + std::string(PQerrorMessage(connection_));
    return false;
  }
  const auto rollback = [this]() {
    PGresult* const rolled_back = PQexec(connection_, "ROLLBACK");
    PQclear(rolled_back);
  };
  const std::array<const char*, 1> values = {plan_id.c_str()};
  PGresult* const locked = PQexecParams(
      connection_,
      "SELECT state FROM hyleon_plan WHERE plan_id=$1 FOR UPDATE", 1, nullptr,
      values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(locked) != PGRES_TUPLES_OK) {
    error = "cannot lock maintenance plan: " + std::string(PQerrorMessage(connection_));
    PQclear(locked);
    rollback();
    return false;
  }
  if (PQntuples(locked) != 1) {
    error = "maintenance plan " + plan_id + " does not exist";
    PQclear(locked);
    rollback();
    return false;
  }
  const std::string state = Column(locked, 0, "state");
  PQclear(locked);
  if (state != "PLANNED") {
    error = "maintenance plan " + plan_id + " is " + state;
    rollback();
    return false;
  }
  PGresult* const tasks = PQexecParams(
      connection_,
      "SELECT * FROM hyleon_plan_task WHERE plan_id=$1 ORDER BY task_id", 1, nullptr,
      values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(tasks) != PGRES_TUPLES_OK) {
    error = "cannot read maintenance plan tasks: " + std::string(PQerrorMessage(connection_));
    PQclear(tasks);
    rollback();
    return false;
  }
  const std::string queued(TaskStateName(TaskState::Queued));
  const std::string attempt = "1";
  for (int row = 0; row < PQntuples(tasks); ++row) {
    const std::string task_id = Column(tasks, row, "task_id");
    const std::string task_type = Column(tasks, row, "task_type");
    const std::string payload = HexDecode(PQgetvalue(tasks, row, PQfnumber(tasks, "payload")));
    const std::string output_prefix = Column(tasks, row, "output_prefix");
    const std::array<const char*, 9> task_values = {
        task_id.c_str(),       task_type.c_str(), payload.c_str(), output_prefix.c_str(),
        queued.c_str(),        "",                "",               attempt.c_str(), nullptr};
    PGresult* const inserted = PQexecParams(
        connection_,
        "INSERT INTO hyleon_task(task_id, task_type, payload, output_prefix, state, result_uri, "
        "error_message, attempt, worker_pod) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)",
        9, nullptr, task_values.data(), nullptr, nullptr, 0);
    if (PQresultStatus(inserted) != PGRES_COMMAND_OK) {
      error = "cannot enqueue maintenance task: " + std::string(PQerrorMessage(connection_));
      PQclear(inserted);
      PQclear(tasks);
      rollback();
      return false;
    }
    PQclear(inserted);
  }
  PQclear(tasks);
  const char* const update_sql = "UPDATE hyleon_plan SET state='RUNNING' WHERE plan_id=$1";
  PGresult* const updated =
      PQexecParams(connection_, update_sql, 1, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(updated) != PGRES_COMMAND_OK) {
    error = "cannot mark maintenance plan running: " + std::string(PQerrorMessage(connection_));
    PQclear(updated);
    rollback();
    return false;
  }
  PQclear(updated);
  PGresult* const committed = PQexec(connection_, "COMMIT");
  if (PQresultStatus(committed) != PGRES_COMMAND_OK) {
    error = "cannot commit plan execution: " + std::string(PQerrorMessage(connection_));
    PQclear(committed);
    rollback();
    return false;
  }
  PQclear(committed);
  return true;
}

std::vector<PlanTaskStatus> TaskStore::ListPlanTaskStatuses(const std::string& plan_id) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::array<const char*, 1> values = {plan_id.c_str()};
  PGresult* const result = PQexecParams(
      connection_,
      "SELECT t.state, t.result_text, t.error_message FROM hyleon_plan_task p "
      "JOIN hyleon_task t ON t.task_id = p.task_id WHERE p.plan_id=$1 ORDER BY p.task_id",
      1, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot read maintenance plan task states: " + message);
  }
  std::vector<PlanTaskStatus> statuses;
  statuses.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    PlanTaskStatus status;
    status.state = Column(result, row, "state");
    status.result_text =
        IsNull(result, row, "result_text") ? "" : Column(result, row, "result_text");
    status.error_message =
        IsNull(result, row, "error_message") ? "" : Column(result, row, "error_message");
    statuses.push_back(std::move(status));
  }
  PQclear(result);
  return statuses;
}

void TaskStore::SetPlanState(const std::string& plan_id, const std::string& state) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::array<const char*, 2> values = {state.c_str(), plan_id.c_str()};
  PGresult* const result = PQexecParams(
      connection_, "UPDATE hyleon_plan SET state=$1 WHERE plan_id=$2", 2, nullptr,
      values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw TaskStoreError("cannot update maintenance plan state: " + message);
  }
  PQclear(result);
}

}
