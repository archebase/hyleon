#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace hyleon::dag {

// Request passed from a scenario plan rule to the distributed DAG runtime.
// The plan itself is a serialized hyleon.dag.v1.DistributedPlan; keeping the
// hook free of protobuf headers lets the storage extension submit plans
// without depending on the server scheduler implementation.
struct PlanSubmitRequest {
  std::string plan_proto;
  std::string command;
  std::string sql_text;
  std::string user_name;
  std::string session_id;
  int pg_backend_pid = 0;
  std::string table_catalog;
  std::string table_schema;
  std::string table_name;
  int64_t table_id = 0;
  int64_t base_dataset_version = 0;
  int64_t base_tsn = 0;
};

struct PlanSubmitResult {
  bool ok = false;
  std::string query_id;
  std::string plan_id;
  std::string error_sqlstate;
  std::string error_message;
  std::string metrics_json;
  std::vector<std::pair<std::string, std::string>> runtime_rows;
};

using PlanSubmitter = std::function<PlanSubmitResult(const PlanSubmitRequest&)>;

void SetPlanSubmitter(PlanSubmitter submitter);
bool HasPlanSubmitter();
PlanSubmitResult SubmitPlan(const PlanSubmitRequest& request);

}  // namespace hyleon::dag
