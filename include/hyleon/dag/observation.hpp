#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hyleon::dag {

struct DagQueryObservation {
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
  double duration_ms = 0;
  std::string error_sqlstate;
  std::string error_message;
  std::string created_at;
  std::string started_at;
  std::string finished_at;
  std::string plan_text;
};

struct DagStageObservation {
  std::string query_id;
  std::string plan_id;
  std::string stage_id;
  int32_t stage_no = 0;
  std::string kind;
  std::string name;
  std::string state;
  int32_t task_count = 0;
  std::string operator_tree;
  double execution_ms = 0;
  double elapsed_ms = 0;
  std::string ready_at;
  std::string started_at;
  std::string finished_at;
};

struct DagTaskObservation {
  std::string query_id;
  std::string plan_id;
  std::string task_id;
  std::string stage_id;
  std::string operator_name;
  std::string partition_key;
  std::string state;
  int32_t attempt = 0;
  std::string worker_pod;
  int64_t rows_processed = 0;
  int64_t bytes_written = 0;
  double duration_ms = 0;
  std::string started_at;
  std::string finished_at;
  std::string error_sqlstate;
  std::string error_message;
};

struct DagExchangeObservation {
  std::string query_id;
  std::string exchange_id;
  std::string from_stage;
  std::string to_stage;
  std::string state;
  std::string kind;
  std::string partitioning;
  std::string transport;
  double writer_ready_ms = 0;
  double consume_ms = 0;
  std::string created_at;
  std::string writer_ready_at;
  std::string consumed_at;
  std::string endpoints_json;
};

class DagObservationSource {
public:
  virtual ~DagObservationSource() = default;
  virtual std::vector<DagQueryObservation> ListQueries() = 0;
  virtual std::vector<DagStageObservation> ListStages(const std::string& query_id) = 0;
  virtual std::vector<DagTaskObservation> ListTasks(const std::string& query_id) = 0;
  virtual std::vector<DagExchangeObservation> ListExchanges(const std::string& query_id) = 0;
};

void SetDagObservationSource(DagObservationSource* source);
DagObservationSource* GetDagObservationSource();

}  // namespace hyleon::dag
