#include "hyleon/server/task_store.hpp"

#include <libpq-fe.h>
#include <cstddef>
#include <cstdint>

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::server {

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
    throw ServerlessTaskStoreError("invalid bytea value");
  }
  decoded.reserve(value.size() / 2);
  for (std::size_t index = 0; index < value.size(); index += 2) {
    const int high = HexValue(value[index]);
    const int low = HexValue(value[index + 1]);
    if (high < 0 || low < 0) {
      throw ServerlessTaskStoreError("invalid bytea value");
    }
    decoded.push_back(static_cast<char>((static_cast<unsigned int>(high) << 4U) |
                                        static_cast<unsigned int>(low)));
  }
  return decoded;
}

std::string Column(const PGresult* result, int row, const char* name) {
  const int column = PQfnumber(result, name);
  if (column < 0) {
    throw ServerlessTaskStoreError(std::string("missing column ") + name);
  }
  return {PQgetvalue(result, row, column)};
}

bool IsNull(const PGresult* result, int row, const char* name) {
  const int column = PQfnumber(result, name);
  if (column < 0) {
    throw ServerlessTaskStoreError(std::string("missing column ") + name);
  }
  return PQgetisnull(result, row, column) == 1;
}

ServerlessTaskRecord ReadTask(const PGresult* result, int row) {
  ServerlessTaskRecord task;
  task.task_id = Column(result, row, "task_id");
  task.task_type = Column(result, row, "task_type");
  task.payload = HexDecode(PQgetvalue(result, row, PQfnumber(result, "payload")));
  task.output_prefix = Column(result, row, "output_prefix");
  const auto state = ParseTaskState(Column(result, row, "state"));
  if (!state.has_value()) {
    throw ServerlessTaskStoreError("invalid task state in hyleon_task");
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

std::string_view TaskStateName(ServerlessTaskState state) {
  switch (state) {
    case ServerlessTaskState::Queued:
      return "QUEUED";
    case ServerlessTaskState::Running:
      return "RUNNING";
    case ServerlessTaskState::Succeeded:
      return "SUCCEEDED";
    case ServerlessTaskState::Failed:
      return "FAILED";
    case ServerlessTaskState::Cancelled:
      return "CANCELLED";
  }
  return "UNKNOWN";
}

std::optional<ServerlessTaskState> ParseTaskState(std::string_view name) {
  if (name == "QUEUED") {
    return ServerlessTaskState::Queued;
  }
  if (name == "RUNNING") {
    return ServerlessTaskState::Running;
  }
  if (name == "SUCCEEDED") {
    return ServerlessTaskState::Succeeded;
  }
  if (name == "FAILED") {
    return ServerlessTaskState::Failed;
  }
  if (name == "CANCELLED") {
    return ServerlessTaskState::Cancelled;
  }
  return std::nullopt;
}

ServerlessTaskStore::ServerlessTaskStore(std::string dsn) : dsn_(std::move(dsn)) {}

ServerlessTaskStore::~ServerlessTaskStore() {
  if (connection_ != nullptr) {
    PQfinish(connection_);
  }
}

void ServerlessTaskStore::Connect() {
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
    throw ServerlessTaskStoreError("cannot connect to metadata PostgreSQL: " + message);
  }
}

void ServerlessTaskStore::EnsureConnected() {
  if (connection_ == nullptr || PQstatus(connection_) != CONNECTION_OK) {
    Connect();
  }
}

void ServerlessTaskStore::Initialize() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const char* const sql = R"SQL(
CREATE TABLE IF NOT EXISTS hyleon_task (
  task_id TEXT PRIMARY KEY,
  task_type TEXT NOT NULL,
  payload BYTEA NOT NULL,
  output_prefix TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL,
  result_uri TEXT,
  error_message TEXT,
  attempt INTEGER NOT NULL DEFAULT 1,
  worker_pod TEXT
)
)SQL";
  PGresult* const result = PQexec(connection_, sql);
  if (PQresultStatus(result) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw ServerlessTaskStoreError("cannot initialize hyleon_task: " + message);
  }
  PQclear(result);
}

void ServerlessTaskStore::CreateTask(const ServerlessTaskRecord& task) {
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
    throw ServerlessTaskStoreError("cannot create task: " + message);
  }
  PQclear(result);
}

std::optional<ServerlessTaskRecord> ServerlessTaskStore::GetTask(const std::string& task_id) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::array<const char*, 1> values = {task_id.c_str()};
  PGresult* const result = PQexecParams(connection_, "SELECT * FROM hyleon_task WHERE task_id=$1",
                                        1, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw ServerlessTaskStoreError("cannot read task: " + message);
  }
  std::optional<ServerlessTaskRecord> task;
  if (PQntuples(result) == 1) {
    task = ReadTask(result, 0);
  }
  PQclear(result);
  return task;
}

int64_t ServerlessTaskStore::CountQueuedTasks() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const result =
      PQexec(connection_, "SELECT count(*) FROM hyleon_task WHERE state='QUEUED'");
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw ServerlessTaskStoreError("cannot count queued tasks: " + message);
  }
  const int64_t count = std::stoll(Column(result, 0, "count"));
  PQclear(result);
  return count;
}

std::vector<ServerlessTaskRecord> ServerlessTaskStore::ListRunningTasks() {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  PGresult* const result = PQexec(connection_, "SELECT * FROM hyleon_task WHERE state='RUNNING'");
  if (PQresultStatus(result) != PGRES_TUPLES_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw ServerlessTaskStoreError("cannot list running tasks: " + message);
  }
  std::vector<ServerlessTaskRecord> tasks;
  tasks.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    tasks.push_back(ReadTask(result, row));
  }
  PQclear(result);
  return tasks;
}

std::vector<ServerlessTaskRecord> ServerlessTaskStore::ClaimQueuedTasks(
    int limit, const std::string& worker_pod) {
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
    throw ServerlessTaskStoreError("cannot claim queued tasks: " + message);
  }
  std::vector<ServerlessTaskRecord> tasks;
  tasks.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    tasks.push_back(ReadTask(result, row));
  }
  PQclear(result);
  return tasks;
}

bool ServerlessTaskStore::CommitTaskResult(const std::string& task_id, int attempt,
                                           const std::string& worker_pod, ServerlessTaskState state,
                                           const std::string& result_uri,
                                           const std::string& error_message) {
  const std::lock_guard lock(mutex_);
  EnsureConnected();
  const std::string attempt_text = std::to_string(attempt);
  const std::string state_text(TaskStateName(state));
  const std::array<const char*, 6> values = {state_text.c_str(),    result_uri.c_str(),
                                             error_message.c_str(), task_id.c_str(),
                                             attempt_text.c_str(),  worker_pod.c_str()};
  PGresult* const result = PQexecParams(
      connection_,
      "UPDATE hyleon_task SET state=$1, result_uri=$2, error_message=$3, worker_pod=NULL "
      "WHERE task_id=$4 AND attempt=$5 AND worker_pod=$6 AND state='RUNNING'",
      6, nullptr, values.data(), nullptr, nullptr, 0);
  if (PQresultStatus(result) != PGRES_COMMAND_OK) {
    const std::string message = PQerrorMessage(connection_);
    PQclear(result);
    throw ServerlessTaskStoreError("cannot finish task: " + message);
  }
  const int rows = std::stoi(PQcmdTuples(result));
  PQclear(result);
  return rows == 1;
}

std::optional<ServerlessTaskRecord> ServerlessTaskStore::CancelTask(const std::string& task_id,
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
    throw ServerlessTaskStoreError("cannot cancel task: " + message);
  }
  std::optional<ServerlessTaskRecord> task;
  if (PQntuples(result) == 1) {
    task = ReadTask(result, 0);
  }
  PQclear(result);
  return task;
}

bool ServerlessTaskStore::RequeueTask(const std::string& task_id, int attempt,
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
    throw ServerlessTaskStoreError("cannot requeue task: " + message);
  }
  const int rows = std::stoi(PQcmdTuples(result));
  PQclear(result);
  return rows == 1;
}

}
