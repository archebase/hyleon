#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "hyleon/dag/submit.hpp"
#include "hyleon/dag/observation.hpp"
#include "hyleon/dag/v1/plan.pb.h"

namespace hyleon::server {

class DagStoreError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

struct DagQueryStatus {
  std::string query_id;
  std::string plan_id;
  std::string state;
  std::string metrics_json;
  std::string error_sqlstate;
  std::string error_message;
};

struct DagQueryRecord {
  std::string query_id;
  std::string plan_id;
  std::string plan_kind;
  std::string execution_mode;
  std::string state;
  std::string command;
  std::string sql_text;
  std::string user_name;
  std::string session_id;
  int32_t pg_backend_pid = 0;
  std::string current_stage;
  int32_t stage_count = 0;
  int32_t tasks_total = 0;
  int32_t tasks_done = 0;
  int64_t table_id = 0;
  int64_t base_dataset_version = 0;
  int64_t base_tsn = 0;
  std::string scenario_spec_type_url;
  std::string scenario_spec_proto;
  std::string plan_proto;
  std::string metrics_json;
  std::string error_sqlstate;
  std::string error_message;
  std::string created_at;
  std::string started_at;
  std::string finished_at;
};

struct DagPlanRecord {
  std::string plan_id;
  std::string query_id;
  std::string state;
  std::string plan_proto;
  std::string scenario_spec;
};

struct DagStageRecord {
  std::string plan_id;
  std::string stage_id;
  uint32_t stage_no = 0;
  std::string kind;
  std::string name;
  std::string state;
  uint32_t task_count = 0;
  std::vector<std::string> depends_on_stage_ids;
  std::string input_exchange_proto;
  std::string output_exchange_proto;
  std::string operator_dag_proto;
};

struct DagTaskRecord {
  std::string task_id;
  std::string query_id;
  std::string plan_id;
  std::string stage_id;
  std::string operator_name;
  std::string partition_key;
  std::string payload_proto;
  std::string state;
  int attempt = 0;
  std::string worker_pod;
  std::string result_proto;
  std::string result_uri;
  std::string metrics_json;
  int64_t rows_processed = 0;
  int64_t bytes_written = 0;
  std::string error_sqlstate;
  std::string error_message;
};

struct DagExchangeRecord {
  std::string exchange_id;
  std::string plan_id;
  std::string from_stage;
  std::string to_stage;
  std::string spec_proto;
  std::string state;
  std::vector<std::string> writer_tasks;
  std::vector<std::string> reader_tasks;
};

struct DagEndpointRecord {
  std::string exchange_id;
  std::string writer_task_id;
  int attempt = 0;
  std::string host;
  uint32_t port = 0;
  std::string ticket_proto;
  std::string arrow_schema_ipc;
  int64_t lease_epoch = 0;
};

class DagStore {
public:
  explicit DagStore(std::string dsn);
  ~DagStore();
  DagStore(const DagStore&) = delete;
  DagStore& operator=(const DagStore&) = delete;

  void Initialize();
  std::string CreatePlan(const hyleon::dag::PlanSubmitRequest& request,
                         const std::string& plan_proto);
  [[nodiscard]] std::optional<DagQueryStatus> GetQueryStatus(const std::string& query_id);
  [[nodiscard]] std::vector<DagPlanRecord> ListRunningPlans();
  [[nodiscard]] std::vector<DagStageRecord> ListStages(const std::string& plan_id);
  [[nodiscard]] std::vector<DagTaskRecord> ListTasks(const std::string& plan_id);
  [[nodiscard]] std::vector<DagExchangeRecord> ListExchanges(const std::string& plan_id);
  [[nodiscard]] std::vector<DagEndpointRecord> ListEndpoints(const std::string& plan_id);
  [[nodiscard]] std::vector<DagQueryRecord> ListQueries();
  [[nodiscard]] std::optional<DagQueryRecord> FindQuery(const std::string& query_id);
  [[nodiscard]] std::vector<std::pair<std::string, std::string>> ExplainAnalyzeRows(
      const std::string& plan_id);
  [[nodiscard]] std::vector<hyleon::dag::DagQueryObservation> ObserveQueries();
  [[nodiscard]] std::vector<hyleon::dag::DagStageObservation> ObserveStages(
      const std::string& query_id);
  [[nodiscard]] std::vector<hyleon::dag::DagTaskObservation> ObserveTasks(
      const std::string& query_id);
  [[nodiscard]] std::vector<hyleon::dag::DagExchangeObservation> ObserveExchanges(
      const std::string& query_id);
  void UpdateStageState(const std::string& plan_id, const std::string& stage_id,
                        const std::string& state);
  void QueueTask(const std::string& task_id, const std::string& payload_proto);
  void UpdateExchangeState(const std::string& plan_id, const std::string& exchange_id,
                           const std::string& state);
  void UpdateQueryState(const std::string& query_id, const std::string& state,
                        const std::string& current_stage, int tasks_done,
                        const std::string& metrics_json, const std::string& error_sqlstate,
                        const std::string& error_message);
  void UpdatePlanState(const std::string& plan_id, const std::string& state,
                       const std::string& metrics_json);
  void FailStageTasks(const std::string& plan_id, const std::string& stage_id);
  void RequeueFailedTask(const std::string& task_id);
  [[nodiscard]] std::vector<DagTaskRecord> ListRunningTasks();
  bool RequeueTask(const std::string& task_id, int attempt, const std::string& worker_pod);
  [[nodiscard]] int64_t CountQueuedTasks();
  [[nodiscard]] std::optional<DagTaskRecord> ClaimTask(const std::string& worker_pod,
                                                       int lease_seconds);
  bool CommitTaskResult(const DagTaskRecord& task, const hyleon::dag::v1::TaskResult& result);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class DagStoreObservationSource final : public hyleon::dag::DagObservationSource {
public:
  explicit DagStoreObservationSource(DagStore& store) : store_(store) {}
  std::vector<hyleon::dag::DagQueryObservation> ListQueries() override {
    return store_.ObserveQueries();
  }
  std::vector<hyleon::dag::DagStageObservation> ListStages(const std::string& query_id) override {
    return store_.ObserveStages(query_id);
  }
  std::vector<hyleon::dag::DagTaskObservation> ListTasks(const std::string& query_id) override {
    return store_.ObserveTasks(query_id);
  }
  std::vector<hyleon::dag::DagExchangeObservation> ListExchanges(
      const std::string& query_id) override {
    return store_.ObserveExchanges(query_id);
  }

private:
  DagStore& store_;
};

}  // namespace hyleon::server
