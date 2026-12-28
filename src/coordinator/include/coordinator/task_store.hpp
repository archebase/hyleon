#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct pg_conn;

namespace hyleon::coordinator {

enum class TaskState : std::uint8_t {
  Queued = 1,
  Running = 2,
  Succeeded = 3,
  Failed = 4,
  Cancelled = 5,
};

std::string_view TaskStateName(TaskState state);
std::optional<TaskState> ParseTaskState(std::string_view name);

struct TaskRecord {
  std::string task_id;
  std::string task_type;
  std::string payload;
  std::string output_prefix;
  TaskState state = TaskState::Queued;
  std::string result_uri;
  std::string error_message;
  int attempt = 1;
  std::string worker_pod;
};

struct PlanTaskRecord {
  std::string task_id;
  std::string task_type;
  std::string payload;
  std::string output_prefix;
};

struct MaintenancePlanRecord {
  std::string plan_id;
  std::string operation;
  std::string statement;
  std::string state = "PLANNED";
  std::vector<PlanTaskRecord> tasks;
};

struct PlanTaskStatus {
  std::string state;
  std::string result_text;
  std::string error_message;
};

class TaskStoreError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

class TaskStore {
public:
  explicit TaskStore(std::string dsn);
  ~TaskStore();
  TaskStore(const TaskStore&) = delete;
  TaskStore& operator=(const TaskStore&) = delete;
  TaskStore(TaskStore&&) = delete;
  TaskStore& operator=(TaskStore&&) = delete;

  void Initialize();
  void CreateTask(const TaskRecord& task);
  [[nodiscard]] std::optional<TaskRecord> GetTask(const std::string& task_id);
  [[nodiscard]] int64_t CountQueuedTasks();
  [[nodiscard]] std::vector<TaskRecord> ListRunningTasks();
  [[nodiscard]] std::vector<TaskRecord> ClaimQueuedTasks(int limit, const std::string& worker_pod);
  [[nodiscard]] bool CommitTaskResult(const std::string& task_id, int attempt,
                                      const std::string& worker_pod, TaskState state,
                                      const std::string& result_uri,
                                      const std::string& result_text,
                                      const std::string& error_message);
  [[nodiscard]] std::optional<TaskRecord> CancelTask(const std::string& task_id,
                                                     const std::string& reason);
  [[nodiscard]] bool RequeueTask(const std::string& task_id, int attempt,
                                 const std::string& worker_pod);
  void CreatePlan(const MaintenancePlanRecord& plan);
  [[nodiscard]] std::optional<MaintenancePlanRecord> GetPlan(const std::string& plan_id);
  [[nodiscard]] bool StartPlanExecution(const std::string& plan_id, std::string& error);
  [[nodiscard]] std::vector<PlanTaskStatus> ListPlanTaskStatuses(const std::string& plan_id);
  void SetPlanState(const std::string& plan_id, const std::string& state);

private:
  void Connect();
  void EnsureConnected();

  std::string dsn_;
  pg_conn* connection_ = nullptr;
  std::mutex mutex_;
};

}
