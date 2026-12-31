#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct pg_conn;

namespace hyleon::server {

enum class ServerlessTaskState : std::uint8_t {
  Queued = 1,
  Running = 2,
  Succeeded = 3,
  Failed = 4,
  Cancelled = 5,
};

std::string_view TaskStateName(ServerlessTaskState state);
std::optional<ServerlessTaskState> ParseTaskState(std::string_view name);

struct ServerlessTaskRecord {
  std::string task_id;
  std::string task_type;
  std::string payload;
  std::string output_prefix;
  ServerlessTaskState state = ServerlessTaskState::Queued;
  std::string result_uri;
  std::string error_message;
  int attempt = 1;
  std::string worker_pod;
};

class ServerlessTaskStoreError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

class ServerlessTaskStore {
public:
  explicit ServerlessTaskStore(std::string dsn);
  ~ServerlessTaskStore();
  ServerlessTaskStore(const ServerlessTaskStore&) = delete;
  ServerlessTaskStore& operator=(const ServerlessTaskStore&) = delete;
  ServerlessTaskStore(ServerlessTaskStore&&) = delete;
  ServerlessTaskStore& operator=(ServerlessTaskStore&&) = delete;

  void Initialize();
  void CreateTask(const ServerlessTaskRecord& task);
  [[nodiscard]] std::optional<ServerlessTaskRecord> GetTask(const std::string& task_id);
  [[nodiscard]] int64_t CountQueuedTasks();
  [[nodiscard]] std::vector<ServerlessTaskRecord> ListRunningTasks();
  [[nodiscard]] std::vector<ServerlessTaskRecord> ClaimQueuedTasks(int limit,
                                                                   const std::string& worker_pod);
  [[nodiscard]] bool CommitTaskResult(const std::string& task_id, int attempt,
                                      const std::string& worker_pod, ServerlessTaskState state,
                                      const std::string& result_uri,
                                      const std::string& error_message);
  [[nodiscard]] std::optional<ServerlessTaskRecord> CancelTask(const std::string& task_id,
                                                               const std::string& reason);
  [[nodiscard]] bool RequeueTask(const std::string& task_id, int attempt,
                                 const std::string& worker_pod);

private:
  void Connect();
  void EnsureConnected();

  std::string dsn_;
  pg_conn* connection_ = nullptr;
  std::mutex mutex_;
};

}
