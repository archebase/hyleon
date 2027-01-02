#include "hyleon/server/dag_store.hpp"

#include "hyleon/dag/plan_renderer.hpp"

#include <libpq-fe.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::server {
namespace {

std::string HexEncode(std::string_view bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string encoded = "\\x";
  encoded.reserve(2 + bytes.size() * 2);
  for (const unsigned char byte : bytes) {
    encoded.push_back(kHex[byte >> 4U]);
    encoded.push_back(kHex[byte & 0x0fU]);
  }
  return encoded;
}

int HexValue(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

std::string HexDecode(std::string_view value) {
  if (value.starts_with("\\x")) value.remove_prefix(2);
  std::string decoded;
  if (value.size() % 2 != 0) throw DagStoreError("invalid bytea value");
  decoded.reserve(value.size() / 2);
  for (std::size_t i = 0; i < value.size(); i += 2) {
    const int high = HexValue(value[i]);
    const int low = HexValue(value[i + 1]);
    if (high < 0 || low < 0) throw DagStoreError("invalid bytea value");
    decoded.push_back(static_cast<char>((static_cast<unsigned>(high) << 4U) | static_cast<unsigned>(low)));
  }
  return decoded;
}

std::string Column(const PGresult* result, int row, const char* name) {
  const int col = PQfnumber(result, name);
  if (col < 0) throw DagStoreError(std::string("missing column ") + name);
  if (PQgetisnull(result, row, col) == 1) return {};
  return {PQgetvalue(result, row, col)};
}

bool IsNull(const PGresult* result, int row, const char* name) {
  const int col = PQfnumber(result, name);
  if (col < 0) throw DagStoreError(std::string("missing column ") + name);
  return PQgetisnull(result, row, col) == 1;
}

std::string SqlBytes(const PGresult* result, int row, const char* name) {
  if (IsNull(result, row, name)) return {};
  return HexDecode(Column(result, row, name));
}

class PgResult {
public:
  PgResult(PGresult* result, PGconn* connection, ExecStatusType expected, std::string_view operation)
      : result_(result) {
    if (result_ == nullptr || PQresultStatus(result_) != expected) {
      const std::string message = connection != nullptr ? PQerrorMessage(connection) : "no connection";
      if (result_ != nullptr) PQclear(result_);
      result_ = nullptr;
      throw DagStoreError(std::string(operation) + ": " + message);
    }
  }
  PgResult(PgResult&& other) noexcept : result_(other.result_) { other.result_ = nullptr; }
  PgResult& operator=(PgResult&& other) noexcept {
    if (this != &other) {
      if (result_ != nullptr) PQclear(result_);
      result_ = other.result_;
      other.result_ = nullptr;
    }
    return *this;
  }
  PgResult(const PgResult&) = delete;
  PgResult& operator=(const PgResult&) = delete;
  ~PgResult() { if (result_ != nullptr) PQclear(result_); }
  PGresult* Get() const { return result_; }
private:
  PGresult* result_ = nullptr;
};

std::string PlanKindName(hyleon::dag::v1::PlanKind kind) {
  switch (kind) {
    case hyleon::dag::v1::PLAN_KIND_ADD_INDEX: return "ADD_INDEX";
    default: return "UNSPECIFIED";
  }
}

std::string StageKindName(hyleon::dag::v1::StageKind kind) {
  switch (kind) {
    case hyleon::dag::v1::STAGE_KIND_EXECUTE: return "EXECUTE";
    case hyleon::dag::v1::STAGE_KIND_FINALIZE: return "FINALIZE";
    default: return "UNSPECIFIED";
  }
}

std::string GenerateUuid() {
  static thread_local std::mt19937_64 rng(std::random_device{}());
  std::uniform_int_distribution<uint64_t> uint64_dist;
  const uint64_t a = uint64_dist(rng);
  const uint64_t b = uint64_dist(rng);
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%016llx-%016llx",
                static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
  return buffer;
}

DagTaskRecord ReadTaskRow(const PGresult* result, int row) {
  DagTaskRecord task;
  task.task_id = Column(result, row, "task_id");
  task.query_id = Column(result, row, "query_id");
  task.plan_id = Column(result, row, "plan_id");
  task.stage_id = Column(result, row, "stage_id");
  task.operator_name = Column(result, row, "operator_name");
  task.partition_key = Column(result, row, "partition_key");
  task.payload_proto = SqlBytes(result, row, "payload_proto");
  task.state = Column(result, row, "state");
  task.attempt = std::stoi(Column(result, row, "attempt"));
  task.worker_pod = Column(result, row, "worker_pod");
  task.result_proto = SqlBytes(result, row, "result_proto");
  task.result_uri = Column(result, row, "result_uri");
  task.metrics_json = Column(result, row, "metrics_json");
  task.rows_processed = std::stoll(Column(result, row, "rows_processed"));
  task.bytes_written = std::stoll(Column(result, row, "bytes_written"));
  task.error_sqlstate = Column(result, row, "error_sqlstate");
  task.error_message = Column(result, row, "error_message");
  return task;
}

constexpr const char* kQueryColumns =
    "SELECT query_id, plan_id, plan_kind, execution_mode, state, command, sql_text, user_name, "
    "session_id, pg_backend_pid, COALESCE(current_stage,'') AS current_stage, stage_count, "
    "tasks_total, tasks_done, table_id, base_dataset_version, base_tsn, "
    "scenario_spec_type_url, scenario_spec_proto, plan_proto, "
    "COALESCE(metrics_json,'') AS metrics_json, "
    "COALESCE(error_sqlstate,'') AS error_sqlstate, "
    "COALESCE(error_message,'') AS error_message, "
    "COALESCE(created_at::text,'') AS created_at, "
    "COALESCE(started_at::text,'') AS started_at, "
    "COALESCE(finished_at::text,'') AS finished_at "
    ", COALESCE(EXTRACT(EPOCH FROM (COALESCE(finished_at, now()) - started_at))*1000, 0) AS duration_ms "
    "FROM hyleon_query ";

DagQueryRecord ReadQueryRow(const PGresult* result, int row) {
  DagQueryRecord query;
  query.query_id = Column(result, row, "query_id");
  query.plan_id = Column(result, row, "plan_id");
  query.plan_kind = Column(result, row, "plan_kind");
  query.execution_mode = Column(result, row, "execution_mode");
  query.state = Column(result, row, "state");
  query.command = Column(result, row, "command");
  query.sql_text = Column(result, row, "sql_text");
  query.user_name = Column(result, row, "user_name");
  query.session_id = Column(result, row, "session_id");
  query.pg_backend_pid = std::stoi(Column(result, row, "pg_backend_pid"));
  query.current_stage = Column(result, row, "current_stage");
  query.stage_count = std::stoi(Column(result, row, "stage_count"));
  query.tasks_total = std::stoi(Column(result, row, "tasks_total"));
  query.tasks_done = std::stoi(Column(result, row, "tasks_done"));
  query.table_id = std::stoll(Column(result, row, "table_id"));
  query.base_dataset_version = std::stoll(Column(result, row, "base_dataset_version"));
  query.base_tsn = std::stoll(Column(result, row, "base_tsn"));
  query.scenario_spec_type_url = Column(result, row, "scenario_spec_type_url");
  query.scenario_spec_proto = SqlBytes(result, row, "scenario_spec_proto");
  query.plan_proto = SqlBytes(result, row, "plan_proto");
  query.metrics_json = Column(result, row, "metrics_json");
  query.error_sqlstate = Column(result, row, "error_sqlstate");
  query.error_message = Column(result, row, "error_message");
  query.created_at = Column(result, row, "created_at");
  query.started_at = Column(result, row, "started_at");
  query.finished_at = Column(result, row, "finished_at");
  return query;
}

}

struct DagStore::Impl {
  explicit Impl(std::string dsn_p) : dsn(std::move(dsn_p)) {}
  std::string dsn;
  PGconn* connection = nullptr;
  std::mutex mutex;

  void Connect() {
    if (connection != nullptr) {
      PQfinish(connection);
      connection = nullptr;
    }
    connection = PQconnectdb(dsn.c_str());
    if (connection == nullptr || PQstatus(connection) != CONNECTION_OK) {
      const std::string message = connection != nullptr ? PQerrorMessage(connection) : "PQconnectdb null";
      if (connection != nullptr) {
        PQfinish(connection);
        connection = nullptr;
      }
      throw DagStoreError("cannot connect to metadata PostgreSQL: " + message);
    }
  }

  void EnsureConnected() {
    if (connection == nullptr || PQstatus(connection) != CONNECTION_OK) Connect();
  }

  PgResult Query(const std::string& sql, const std::vector<const char*>& values,
                 ExecStatusType expected, std::string_view operation) {
    EnsureConnected();
    const int count = static_cast<int>(values.size());
    PGresult* raw = PQexecParams(connection, sql.c_str(), count, nullptr,
                                 count == 0 ? nullptr : values.data(), nullptr, nullptr, 0);
    return PgResult(raw, connection, expected, operation);
  }

  PgResult Query(const std::string& sql, std::string_view operation) {
    return Query(sql, {}, PGRES_TUPLES_OK, operation);
  }

  void Exec(const std::string& sql, std::string_view operation) {
    EnsureConnected();
    PgResult result(PQexec(connection, sql.c_str()), connection, PGRES_COMMAND_OK, operation);
  }

  void ExecParams(const std::string& sql, const std::vector<const char*>& values,
                  std::string_view operation) {
    PgResult result = Query(sql, values, PGRES_COMMAND_OK, operation);
  }
};

DagStore::DagStore(std::string dsn) : impl_(std::make_unique<Impl>(std::move(dsn))) {}
DagStore::~DagStore() {
  if (impl_->connection != nullptr) PQfinish(impl_->connection);
}

void DagStore::Initialize() {
  const std::lock_guard lock(impl_->mutex);
  impl_->Exec(
      "CREATE TABLE IF NOT EXISTS hyleon_dag_schema_version ("
      "version INTEGER PRIMARY KEY, applied_at TIMESTAMPTZ NOT NULL DEFAULT now())",
      "create DAG schema version table");
  PgResult version = impl_->Query(
      "SELECT count(*) AS n FROM hyleon_dag_schema_version WHERE version=2",
      "read DAG schema version");
  if (std::stoll(Column(version.Get(), 0, "n")) == 0) {
    impl_->Exec(
        "DROP VIEW IF EXISTS hyleon_query_status;"
        "DROP VIEW IF EXISTS hyleon_query_stages;"
        "DROP VIEW IF EXISTS hyleon_query_tasks;"
        "DROP VIEW IF EXISTS hyleon_query_exchanges;"
        "DROP TABLE IF EXISTS hyleon_query, hyleon_dag_plan, hyleon_dag_stage, hyleon_dag_task, "
        "hyleon_dag_exchange, hyleon_dag_exchange_endpoint",
        "drop pre-ablation DAG metadata tables");
  }
  const char* const sql = R"SQL(
CREATE TABLE IF NOT EXISTS hyleon_query (
  query_id TEXT PRIMARY KEY,
  plan_id TEXT NOT NULL UNIQUE,
  plan_kind TEXT NOT NULL,
  execution_mode TEXT NOT NULL DEFAULT 'distributed',
  state TEXT NOT NULL,
  command TEXT NOT NULL DEFAULT '',
  sql_text TEXT NOT NULL DEFAULT '',
  user_name TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  pg_backend_pid INTEGER NOT NULL DEFAULT 0,
  current_stage TEXT,
  stage_count INTEGER NOT NULL DEFAULT 0,
  tasks_total INTEGER NOT NULL DEFAULT 0,
  tasks_done INTEGER NOT NULL DEFAULT 0,
  table_id BIGINT NOT NULL DEFAULT 0,
  base_dataset_version BIGINT NOT NULL DEFAULT 0,
  base_tsn BIGINT NOT NULL DEFAULT 0,
  scenario_spec_type_url TEXT NOT NULL DEFAULT '',
  scenario_spec_proto BYTEA,
  plan_proto BYTEA NOT NULL,
  metrics_json TEXT,
  error_sqlstate TEXT,
  error_message TEXT,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  started_at TIMESTAMPTZ,
  finished_at TIMESTAMPTZ,
  updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS hyleon_dag_stage (
  plan_id TEXT NOT NULL,
  stage_id TEXT NOT NULL,
  stage_no INTEGER NOT NULL,
  kind TEXT NOT NULL,
  name TEXT NOT NULL,
  state TEXT NOT NULL,
  task_count INTEGER NOT NULL DEFAULT 0,
  ready_at TIMESTAMPTZ,
  started_at TIMESTAMPTZ,
  finished_at TIMESTAMPTZ,
  updated_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  PRIMARY KEY (plan_id, stage_id)
);
CREATE TABLE IF NOT EXISTS hyleon_dag_task (
  task_id TEXT PRIMARY KEY,
  query_id TEXT NOT NULL,
  plan_id TEXT NOT NULL,
  stage_id TEXT NOT NULL,
  operator_name TEXT NOT NULL,
  partition_key TEXT NOT NULL DEFAULT '',
  payload_proto BYTEA NOT NULL,
  state TEXT NOT NULL,
  attempt INTEGER NOT NULL DEFAULT 0,
  worker_pod TEXT,
  lease_expires_at TIMESTAMPTZ,
  result_proto BYTEA,
  result_uri TEXT,
  metrics_json TEXT,
  rows_processed BIGINT NOT NULL DEFAULT 0,
  bytes_written BIGINT NOT NULL DEFAULT 0,
  error_sqlstate TEXT,
  error_message TEXT,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  queued_at TIMESTAMPTZ,
  started_at TIMESTAMPTZ,
  finished_at TIMESTAMPTZ
);
CREATE TABLE IF NOT EXISTS hyleon_dag_exchange (
  exchange_id TEXT PRIMARY KEY,
  plan_id TEXT NOT NULL,
  from_stage TEXT NOT NULL,
  to_stage TEXT NOT NULL,
  state TEXT NOT NULL,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  writer_ready_at TIMESTAMPTZ,
  consumed_at TIMESTAMPTZ,
  updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS hyleon_dag_exchange_endpoint (
  exchange_id TEXT NOT NULL,
  writer_task_id TEXT NOT NULL,
  attempt INTEGER NOT NULL,
  host TEXT NOT NULL,
  port INTEGER NOT NULL,
  ticket_proto BYTEA NOT NULL,
  arrow_schema_ipc BYTEA,
  state TEXT NOT NULL,
  lease_epoch BIGINT NOT NULL DEFAULT 0,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  expires_at TIMESTAMPTZ,
  PRIMARY KEY (exchange_id, writer_task_id, attempt)
);
)SQL";
  impl_->Exec(sql, "initialize DAG metadata tables");
  impl_->Exec(
      "INSERT INTO hyleon_dag_schema_version(version) VALUES(2) ON CONFLICT (version) DO NOTHING",
      "record DAG schema version");
}

std::string DagStore::CreatePlan(const hyleon::dag::PlanSubmitRequest& request,
                                 const std::string& plan_proto) {
  const std::lock_guard lock(impl_->mutex);
  hyleon::dag::v1::DistributedPlan plan;
  if (!plan.ParseFromString(plan_proto)) {
    throw DagStoreError("could not parse DistributedPlan protobuf");
  }
  const std::string query_id = GenerateUuid();
  const std::string plan_id = plan.plan_id().empty() ? GenerateUuid() : plan.plan_id();
  if (plan.plan_id().empty()) plan.set_plan_id(plan_id);
  std::string final_plan_proto;
  plan.SerializeToString(&final_plan_proto);
  const std::string plan_hex = HexEncode(final_plan_proto);
  const std::string scenario_hex = HexEncode(plan.scenario_spec());
  int total_tasks = 0;
  for (const auto& stage : plan.stages()) total_tasks += static_cast<int>(stage.tasks_size());
  const std::string stage_count = std::to_string(plan.stages_size());
  const std::string total_tasks_text = std::to_string(total_tasks);
  const std::string table_id = std::to_string(request.table_id);
  const std::string base_version = std::to_string(request.base_dataset_version);
  const std::string base_tsn = std::to_string(request.base_tsn);
  const std::string pid = std::to_string(request.pg_backend_pid);
  const std::string plan_kind = PlanKindName(plan.plan_kind());

  impl_->Exec("BEGIN", "begin create plan");
  try {
    {
      const std::vector<const char*> v = {
          query_id.c_str(), plan_id.c_str(), plan_kind.c_str(), "distributed", "RUNNING",
          request.command.c_str(), request.sql_text.c_str(), request.user_name.c_str(),
          request.session_id.c_str(), pid.c_str(), stage_count.c_str(), total_tasks_text.c_str(),
          table_id.c_str(), base_version.c_str(), base_tsn.c_str(),
          plan.scenario_spec_type_url().c_str(), scenario_hex.c_str(), plan_hex.c_str()};
      impl_->ExecParams(
          "INSERT INTO hyleon_query(query_id, plan_id, plan_kind, execution_mode, state, command, "
          "sql_text, user_name, session_id, pg_backend_pid, current_stage, stage_count, tasks_total, "
          "tasks_done, table_id, base_dataset_version, base_tsn, scenario_spec_type_url, "
          "scenario_spec_proto, plan_proto, started_at) "
          "VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10::int,NULL,$11::int,$12::int,0,$13::bigint,"
          "$14::bigint,$15::bigint,$16,$17::bytea,$18::bytea,now())",
          v, "insert query record");
    }
    for (const auto& stage : plan.stages()) {
      const std::string stage_task_count = std::to_string(stage.tasks_size());
      const std::string stage_kind = StageKindName(stage.stage_kind());
      const std::string stage_no = std::to_string(stage.stage_no());
      const std::vector<const char*> sv = {
          plan_id.c_str(), stage.stage_id().c_str(), stage_no.c_str(), stage_kind.c_str(),
          stage.name().c_str(), "PENDING", stage_task_count.c_str()};
      impl_->ExecParams(
          "INSERT INTO hyleon_dag_stage(plan_id, stage_id, stage_no, kind, name, state, task_count) "
          "VALUES($1,$2,$3::int,$4,$5,$6,$7::int)",
          sv, "insert stage record");
      for (const auto& task : stage.tasks()) {
        hyleon::dag::v1::TaskPayload payload;
        payload.set_query_id(query_id);
        payload.set_plan_id(plan_id);
        payload.set_stage_id(stage.stage_id());
        payload.set_task_id(task.task_id());
        payload.set_operator_name(task.operator_name());
        payload.set_partition_key(task.partition_key());
        payload.set_attempt(0);
        payload.mutable_operator_dag()->CopyFrom(stage.operator_dag());
        for (const auto& input : stage.inputs()) payload.add_input_exchanges()->CopyFrom(input);
        for (const auto& output : stage.outputs()) payload.add_output_exchanges()->CopyFrom(output);
        if (task.has_params()) payload.mutable_params()->CopyFrom(task.params());
        std::string payload_bytes;
        payload.SerializeToString(&payload_bytes);
        const std::string payload_hex = HexEncode(payload_bytes);
        const std::vector<const char*> tv = {
            task.task_id().c_str(), query_id.c_str(), plan_id.c_str(), stage.stage_id().c_str(),
            task.operator_name().c_str(), task.partition_key().c_str(), payload_hex.c_str()};
        impl_->ExecParams(
            "INSERT INTO hyleon_dag_task(task_id, query_id, plan_id, stage_id, operator_name, "
            "partition_key, payload_proto, state) VALUES($1,$2,$3,$4,$5,$6,$7::bytea,'PENDING')",
            tv, "insert task record");
      }
    }
    for (const auto& stage : plan.stages()) {
      auto insert_exchange = [&](const hyleon::dag::v1::ExchangeSpec& spec) {
        if (spec.kind() == hyleon::dag::v1::EXCHANGE_KIND_LOCAL) return;
        const std::string from_stage =
            spec.from_stage().empty() ? stage.stage_id() : spec.from_stage();
        const std::string to_stage =
            spec.to_stage().empty() ? stage.stage_id() : spec.to_stage();
        const std::vector<const char*> ev = {
            spec.exchange_id().c_str(), plan_id.c_str(), from_stage.c_str(), to_stage.c_str()};
        impl_->ExecParams(
            "INSERT INTO hyleon_dag_exchange(exchange_id, plan_id, from_stage, to_stage, state) "
            "VALUES($1,$2,$3,$4,'PENDING') ON CONFLICT (exchange_id) DO NOTHING",
            ev, "insert exchange record");
      };
      for (const auto& input : stage.inputs()) insert_exchange(input);
      for (const auto& output : stage.outputs()) insert_exchange(output);
    }
    impl_->Exec("COMMIT", "commit plan creation");
  } catch (...) {
    try { impl_->Exec("ROLLBACK", "rollback plan creation"); } catch (...) {}
    throw;
  }
  return query_id;
}

std::optional<DagQueryStatus> DagStore::GetQueryStatus(const std::string& query_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {query_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT query_id, plan_id, state, metrics_json, error_sqlstate, error_message "
      "FROM hyleon_query WHERE query_id=$1", v, PGRES_TUPLES_OK, "read query status");
  if (PQntuples(result.Get()) != 1) return std::nullopt;
  DagQueryStatus status;
  status.query_id = Column(result.Get(), 0, "query_id");
  status.plan_id = Column(result.Get(), 0, "plan_id");
  status.state = Column(result.Get(), 0, "state");
  status.metrics_json = Column(result.Get(), 0, "metrics_json");
  status.error_sqlstate = Column(result.Get(), 0, "error_sqlstate");
  status.error_message = Column(result.Get(), 0, "error_message");
  return status;
}

std::vector<DagPlanRecord> DagStore::ListRunningPlans() {
  const std::lock_guard lock(impl_->mutex);
  PgResult result = impl_->Query(
      "SELECT plan_id, query_id, state, plan_proto, scenario_spec_proto "
      "FROM hyleon_query WHERE state='RUNNING' AND execution_mode='distributed' "
      "ORDER BY created_at", "list running plans");
  std::vector<DagPlanRecord> plans;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    DagPlanRecord plan;
    plan.plan_id = Column(result.Get(), row, "plan_id");
    plan.query_id = Column(result.Get(), row, "query_id");
    plan.state = Column(result.Get(), row, "state");
    plan.plan_proto = SqlBytes(result.Get(), row, "plan_proto");
    plan.scenario_spec = SqlBytes(result.Get(), row, "scenario_spec_proto");
    plans.push_back(std::move(plan));
  }
  return plans;
}

std::vector<DagStageRecord> DagStore::ListStages(const std::string& plan_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {plan_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT plan_id, stage_id, stage_no, kind, name, state, task_count "
      "FROM hyleon_dag_stage WHERE plan_id=$1 ORDER BY stage_no", v, PGRES_TUPLES_OK, "list stages");
  PgResult plan_result = impl_->Query(
      "SELECT plan_proto FROM hyleon_query WHERE plan_id=$1", v, PGRES_TUPLES_OK,
      "load plan for stages");
  hyleon::dag::v1::DistributedPlan plan;
  if (PQntuples(plan_result.Get()) == 1) {
    const std::string plan_proto = SqlBytes(plan_result.Get(), 0, "plan_proto");
    if (!plan.ParseFromString(plan_proto)) {
      throw DagStoreError("stored plan_proto is invalid while listing stages");
    }
  }
  std::map<std::string, const hyleon::dag::v1::PlanFragment*> fragments;
  for (const auto& fragment : plan.stages()) {
    fragments[fragment.stage_id()] = &fragment;
  }
  std::vector<DagStageRecord> stages;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    DagStageRecord stage;
    stage.plan_id = Column(result.Get(), row, "plan_id");
    stage.stage_id = Column(result.Get(), row, "stage_id");
    stage.stage_no = static_cast<uint32_t>(std::stoul(Column(result.Get(), row, "stage_no")));
    stage.kind = Column(result.Get(), row, "kind");
    stage.name = Column(result.Get(), row, "name");
    stage.state = Column(result.Get(), row, "state");
    stage.task_count = static_cast<uint32_t>(std::stoul(Column(result.Get(), row, "task_count")));
    auto fragment = fragments.find(stage.stage_id);
    if (fragment != fragments.end()) {
      for (const auto& dep : fragment->second->depends_on_stage_ids()) {
        stage.depends_on_stage_ids.push_back(dep);
      }
      if (fragment->second->inputs_size() > 0) {
        fragment->second->inputs(0).SerializeToString(&stage.input_exchange_proto);
      }
      if (fragment->second->outputs_size() > 0) {
        fragment->second->outputs(0).SerializeToString(&stage.output_exchange_proto);
      }
      fragment->second->operator_dag().SerializeToString(&stage.operator_dag_proto);
    }
    stages.push_back(std::move(stage));
  }
  return stages;
}

std::vector<DagTaskRecord> DagStore::ListTasks(const std::string& plan_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {plan_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT * FROM hyleon_dag_task WHERE plan_id=$1 ORDER BY stage_id, task_id", v,
      PGRES_TUPLES_OK, "list tasks");
  std::vector<DagTaskRecord> tasks;
  for (int row = 0; row < PQntuples(result.Get()); ++row) tasks.push_back(ReadTaskRow(result.Get(), row));
  return tasks;
}

std::vector<DagExchangeRecord> DagStore::ListExchanges(const std::string& plan_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {plan_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT exchange_id, plan_id, from_stage, to_stage, state "
      "FROM hyleon_dag_exchange WHERE plan_id=$1 ORDER BY exchange_id", v, PGRES_TUPLES_OK,
      "list exchanges");
  PgResult plan_result = impl_->Query(
      "SELECT plan_proto FROM hyleon_query WHERE plan_id=$1", v, PGRES_TUPLES_OK,
      "load plan for exchanges");
  hyleon::dag::v1::DistributedPlan plan;
  if (PQntuples(plan_result.Get()) == 1) {
    const std::string plan_proto = SqlBytes(plan_result.Get(), 0, "plan_proto");
    if (!plan.ParseFromString(plan_proto)) {
      throw DagStoreError("stored plan_proto is invalid while listing exchanges");
    }
  }
  std::vector<DagExchangeRecord> exchanges;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    DagExchangeRecord ex;
    ex.exchange_id = Column(result.Get(), row, "exchange_id");
    ex.plan_id = Column(result.Get(), row, "plan_id");
    ex.from_stage = Column(result.Get(), row, "from_stage");
    ex.to_stage = Column(result.Get(), row, "to_stage");
    ex.state = Column(result.Get(), row, "state");
    for (const auto& fragment : plan.stages()) {
      for (const auto& spec : fragment.inputs()) {
        if (spec.exchange_id() == ex.exchange_id) spec.SerializeToString(&ex.spec_proto);
      }
      for (const auto& spec : fragment.outputs()) {
        if (spec.exchange_id() == ex.exchange_id) spec.SerializeToString(&ex.spec_proto);
      }
      if (fragment.stage_id() == ex.from_stage) {
        for (const auto& task : fragment.tasks()) ex.writer_tasks.push_back(task.task_id());
      }
      if (fragment.stage_id() == ex.to_stage) {
        for (const auto& task : fragment.tasks()) ex.reader_tasks.push_back(task.task_id());
      }
    }
    exchanges.push_back(std::move(ex));
  }
  return exchanges;
}

std::vector<DagEndpointRecord> DagStore::ListEndpoints(const std::string& plan_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {plan_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT e.exchange_id, e.writer_task_id, e.attempt, e.host, e.port, e.ticket_proto, "
      "e.arrow_schema_ipc, e.lease_epoch FROM hyleon_dag_exchange_endpoint e "
      "JOIN hyleon_dag_exchange x ON x.exchange_id=e.exchange_id "
      "WHERE x.plan_id=$1 AND e.state='READY' ORDER BY e.exchange_id, e.writer_task_id", v,
      PGRES_TUPLES_OK, "list endpoints");
  std::vector<DagEndpointRecord> endpoints;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    DagEndpointRecord ep;
    ep.exchange_id = Column(result.Get(), row, "exchange_id");
    ep.writer_task_id = Column(result.Get(), row, "writer_task_id");
    ep.attempt = std::stoi(Column(result.Get(), row, "attempt"));
    ep.host = Column(result.Get(), row, "host");
    ep.port = static_cast<uint32_t>(std::stoul(Column(result.Get(), row, "port")));
    ep.ticket_proto = SqlBytes(result.Get(), row, "ticket_proto");
    ep.arrow_schema_ipc = SqlBytes(result.Get(), row, "arrow_schema_ipc");
    ep.lease_epoch = std::stoll(Column(result.Get(), row, "lease_epoch"));
    endpoints.push_back(std::move(ep));
  }
  return endpoints;
}

std::vector<DagQueryRecord> DagStore::ListQueries() {
  const std::lock_guard lock(impl_->mutex);
  PgResult result = impl_->Query(std::string(kQueryColumns) + "ORDER BY created_at DESC",
                                 "list queries");
  std::vector<DagQueryRecord> queries;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    queries.push_back(ReadQueryRow(result.Get(), row));
  }
  return queries;
}

std::optional<DagQueryRecord> DagStore::FindQuery(const std::string& query_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {query_id.c_str()};
  PgResult result = impl_->Query(std::string(kQueryColumns) + "WHERE query_id=$1", v,
                                 PGRES_TUPLES_OK, "find query");
  if (PQntuples(result.Get()) != 1) return std::nullopt;
  return ReadQueryRow(result.Get(), 0);
}

std::vector<std::pair<std::string, std::string>> DagStore::ExplainAnalyzeRows(
    const std::string& plan_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {plan_id.c_str()};
  auto number = [](const PGresult* result, int row, const char* name) -> double {
    const std::string text = Column(result, row, name);
    return text.empty() ? 0.0 : std::stod(text);
  };
  auto format = [](double value) {
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(3);
    out << value;
    return out.str();
  };
  std::vector<std::pair<std::string, std::string>> rows;
  PgResult query = impl_->Query(
      "SELECT query_id, state, "
      "EXTRACT(EPOCH FROM (COALESCE(finished_at, now()) - started_at))*1000 AS duration_ms "
      "FROM hyleon_query WHERE plan_id=$1",
      v, PGRES_TUPLES_OK, "explain analyze query");
  if (PQntuples(query.Get()) == 1) {
    rows.emplace_back("query", "query_id=" + Column(query.Get(), 0, "query_id") +
                                   " plan_id=" + plan_id +
                                   " state=" + Column(query.Get(), 0, "state") +
                                   " duration_ms=" + format(number(query.Get(), 0, "duration_ms")));
  }
  PgResult stages = impl_->Query(
      "SELECT stage_no, name, state, task_count, "
      "EXTRACT(EPOCH FROM (finished_at - started_at))*1000 AS execution_ms, "
      "EXTRACT(EPOCH FROM (finished_at - ready_at))*1000 AS elapsed_ms "
      "FROM hyleon_dag_stage WHERE plan_id=$1 ORDER BY stage_no",
      v, PGRES_TUPLES_OK, "explain analyze stages");
  for (int row = 0; row < PQntuples(stages.Get()); ++row) {
    rows.emplace_back("stage_" + Column(stages.Get(), row, "stage_no"),
                      "name=" + Column(stages.Get(), row, "name") +
                          " state=" + Column(stages.Get(), row, "state") +
                          " tasks=" + Column(stages.Get(), row, "task_count") +
                          " execution_ms=" + format(number(stages.Get(), row, "execution_ms")) +
                          " elapsed_ms=" + format(number(stages.Get(), row, "elapsed_ms")));
  }
  PgResult tasks = impl_->Query(
      "SELECT task_id, stage_id, operator_name, state, COALESCE(worker_pod,'') AS worker_pod, "
      "rows_processed, bytes_written, "
      "EXTRACT(EPOCH FROM (finished_at - started_at))*1000 AS duration_ms "
      "FROM hyleon_dag_task WHERE plan_id=$1 ORDER BY stage_id, task_id",
      v, PGRES_TUPLES_OK, "explain analyze tasks");
  for (int row = 0; row < PQntuples(tasks.Get()); ++row) {
    rows.emplace_back("task_" + Column(tasks.Get(), row, "task_id"),
                      "stage=" + Column(tasks.Get(), row, "stage_id") +
                          " operator=" + Column(tasks.Get(), row, "operator_name") +
                          " state=" + Column(tasks.Get(), row, "state") +
                          " worker_pod=" + Column(tasks.Get(), row, "worker_pod") +
                          " duration_ms=" + format(number(tasks.Get(), row, "duration_ms")) +
                          " rows=" + Column(tasks.Get(), row, "rows_processed") +
                          " bytes=" + Column(tasks.Get(), row, "bytes_written"));
  }
  PgResult exchanges = impl_->Query(
      "SELECT exchange_id, from_stage, to_stage, state, "
      "EXTRACT(EPOCH FROM (writer_ready_at - created_at))*1000 AS writer_ready_ms, "
      "EXTRACT(EPOCH FROM (consumed_at - writer_ready_at))*1000 AS consume_ms "
      "FROM hyleon_dag_exchange WHERE plan_id=$1 ORDER BY exchange_id",
      v, PGRES_TUPLES_OK, "explain analyze exchanges");
  for (int row = 0; row < PQntuples(exchanges.Get()); ++row) {
    rows.emplace_back("exchange_" + Column(exchanges.Get(), row, "exchange_id"),
                      "from_stage=" + Column(exchanges.Get(), row, "from_stage") +
                          " to_stage=" + Column(exchanges.Get(), row, "to_stage") +
                          " state=" + Column(exchanges.Get(), row, "state") +
                          " writer_ready_ms=" + format(number(exchanges.Get(), row, "writer_ready_ms")) +
                          " consume_ms=" + format(number(exchanges.Get(), row, "consume_ms")));
  }
  return rows;
}

std::vector<hyleon::dag::DagQueryObservation> DagStore::ObserveQueries() {
  const std::lock_guard lock(impl_->mutex);
  PgResult result =
      impl_->Query(std::string(kQueryColumns) + "ORDER BY created_at DESC", "observe queries");
  std::vector<hyleon::dag::DagQueryObservation> observations;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    hyleon::dag::DagQueryObservation observation;
    const auto query = ReadQueryRow(result.Get(), row);
    observation.query_id = query.query_id;
    observation.plan_id = query.plan_id;
    observation.plan_kind = query.plan_kind;
    observation.execution_mode = query.execution_mode;
    observation.state = query.state;
    observation.command = query.command;
    observation.sql_text = query.sql_text;
    observation.user_name = query.user_name;
    observation.session_id = query.session_id;
    observation.pg_backend_pid = query.pg_backend_pid;
    observation.current_stage = query.current_stage;
    observation.stage_count = query.stage_count;
    observation.tasks_total = query.tasks_total;
    observation.tasks_done = query.tasks_done;
    const std::string duration = Column(result.Get(), row, "duration_ms");
    observation.duration_ms = duration.empty() ? 0.0 : std::stod(duration);
    observation.error_sqlstate = query.error_sqlstate;
    observation.error_message = query.error_message;
    observation.created_at = query.created_at;
    observation.started_at = query.started_at;
    observation.finished_at = query.finished_at;
    hyleon::dag::v1::DistributedPlan plan;
    if (!query.plan_proto.empty() && plan.ParseFromString(query.plan_proto)) {
      std::string text;
      for (const auto& row_text : hyleon::dag::RenderDistributedPlan(plan)) {
        if (!text.empty()) text += "\n";
        text += row_text.first + "\n" + row_text.second;
      }
      observation.plan_text = std::move(text);
    }
    observations.push_back(std::move(observation));
  }
  return observations;
}

std::vector<hyleon::dag::DagStageObservation> DagStore::ObserveStages(
    const std::string& query_id) {
  const auto query = FindQuery(query_id);
  if (!query.has_value()) return {};
  hyleon::dag::v1::DistributedPlan plan;
  const bool has_plan = plan.ParseFromString(query->plan_proto);
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {query_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT q.query_id, s.plan_id, s.stage_id, s.stage_no, s.kind, s.name, s.state, "
      "s.task_count, COALESCE(EXTRACT(EPOCH FROM (s.finished_at-s.started_at))*1000,0) AS execution_ms, "
      "COALESCE(EXTRACT(EPOCH FROM (s.finished_at-s.ready_at))*1000,0) AS elapsed_ms, "
      "COALESCE(s.ready_at::text,'') AS ready_at, COALESCE(s.started_at::text,'') AS started_at, "
      "COALESCE(s.finished_at::text,'') AS finished_at "
      "FROM hyleon_dag_stage s JOIN hyleon_query q ON q.plan_id=s.plan_id "
      "WHERE q.query_id=$1 ORDER BY s.stage_no",
      v, PGRES_TUPLES_OK, "observe stages");
  std::vector<hyleon::dag::DagStageObservation> observations;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    hyleon::dag::DagStageObservation observation;
    observation.query_id = Column(result.Get(), row, "query_id");
    observation.plan_id = Column(result.Get(), row, "plan_id");
    observation.stage_id = Column(result.Get(), row, "stage_id");
    observation.stage_no = std::stoi(Column(result.Get(), row, "stage_no"));
    observation.kind = Column(result.Get(), row, "kind");
    observation.name = Column(result.Get(), row, "name");
    observation.state = Column(result.Get(), row, "state");
    observation.task_count = std::stoi(Column(result.Get(), row, "task_count"));
    observation.execution_ms = std::stod(Column(result.Get(), row, "execution_ms"));
    observation.elapsed_ms = std::stod(Column(result.Get(), row, "elapsed_ms"));
    observation.ready_at = Column(result.Get(), row, "ready_at");
    observation.started_at = Column(result.Get(), row, "started_at");
    observation.finished_at = Column(result.Get(), row, "finished_at");
    if (has_plan) {
      for (const auto& stage : plan.stages()) {
        if (stage.stage_id() == observation.stage_id) {
          observation.operator_tree = hyleon::dag::RenderStageOperatorTree(stage);
          break;
        }
      }
    }
    observations.push_back(std::move(observation));
  }
  return observations;
}

std::vector<hyleon::dag::DagTaskObservation> DagStore::ObserveTasks(
    const std::string& query_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {query_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT t.query_id, t.plan_id, t.task_id, t.stage_id, t.operator_name, t.partition_key, "
      "t.state, t.attempt, COALESCE(t.worker_pod,'') AS worker_pod, t.rows_processed, "
      "t.bytes_written, COALESCE(EXTRACT(EPOCH FROM (t.finished_at-t.started_at))*1000,0) AS duration_ms, "
      "COALESCE(t.started_at::text,'') AS started_at, COALESCE(t.finished_at::text,'') AS finished_at, "
      "COALESCE(t.error_sqlstate,'') AS error_sqlstate, COALESCE(t.error_message,'') AS error_message "
      "FROM hyleon_dag_task t JOIN hyleon_query q ON q.query_id=t.query_id "
      "WHERE t.query_id=$1 ORDER BY t.stage_id, t.task_id",
      v, PGRES_TUPLES_OK, "observe tasks");
  std::vector<hyleon::dag::DagTaskObservation> observations;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    hyleon::dag::DagTaskObservation observation;
    observation.query_id = Column(result.Get(), row, "query_id");
    observation.plan_id = Column(result.Get(), row, "plan_id");
    observation.task_id = Column(result.Get(), row, "task_id");
    observation.stage_id = Column(result.Get(), row, "stage_id");
    observation.operator_name = Column(result.Get(), row, "operator_name");
    observation.partition_key = Column(result.Get(), row, "partition_key");
    observation.state = Column(result.Get(), row, "state");
    observation.attempt = std::stoi(Column(result.Get(), row, "attempt"));
    observation.worker_pod = Column(result.Get(), row, "worker_pod");
    observation.rows_processed = std::stoll(Column(result.Get(), row, "rows_processed"));
    observation.bytes_written = std::stoll(Column(result.Get(), row, "bytes_written"));
    observation.duration_ms = std::stod(Column(result.Get(), row, "duration_ms"));
    observation.started_at = Column(result.Get(), row, "started_at");
    observation.finished_at = Column(result.Get(), row, "finished_at");
    observation.error_sqlstate = Column(result.Get(), row, "error_sqlstate");
    observation.error_message = Column(result.Get(), row, "error_message");
    observations.push_back(std::move(observation));
  }
  return observations;
}

std::vector<hyleon::dag::DagExchangeObservation> DagStore::ObserveExchanges(
    const std::string& query_id) {
  const auto query = FindQuery(query_id);
  if (!query.has_value()) return {};
  hyleon::dag::v1::DistributedPlan plan;
  const bool has_plan = plan.ParseFromString(query->plan_proto);
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {query_id.c_str()};
  PgResult result = impl_->Query(
      "SELECT q.query_id, x.exchange_id, x.from_stage, x.to_stage, x.state, "
      "COALESCE(EXTRACT(EPOCH FROM (x.writer_ready_at-x.created_at))*1000,0) AS writer_ready_ms, "
      "COALESCE(EXTRACT(EPOCH FROM (x.consumed_at-x.writer_ready_at))*1000,0) AS consume_ms, "
      "COALESCE(x.created_at::text,'') AS created_at, "
      "COALESCE(x.writer_ready_at::text,'') AS writer_ready_at, "
      "COALESCE(x.consumed_at::text,'') AS consumed_at, "
      "(SELECT COALESCE(json_agg(json_build_object('writer_task_id', e.writer_task_id, "
      "'attempt', e.attempt, 'host', e.host, 'port', e.port, 'state', e.state, "
      "'lease_epoch', e.lease_epoch) ORDER BY e.writer_task_id, e.attempt), '[]'::json)::text "
      " FROM hyleon_dag_exchange_endpoint e WHERE e.exchange_id=x.exchange_id) AS endpoints_json "
      "FROM hyleon_dag_exchange x JOIN hyleon_query q ON q.plan_id=x.plan_id "
      "WHERE q.query_id=$1 ORDER BY x.exchange_id",
      v, PGRES_TUPLES_OK, "observe exchanges");
  std::vector<hyleon::dag::DagExchangeObservation> observations;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    hyleon::dag::DagExchangeObservation observation;
    observation.query_id = Column(result.Get(), row, "query_id");
    observation.exchange_id = Column(result.Get(), row, "exchange_id");
    observation.from_stage = Column(result.Get(), row, "from_stage");
    observation.to_stage = Column(result.Get(), row, "to_stage");
    observation.state = Column(result.Get(), row, "state");
    observation.writer_ready_ms = std::stod(Column(result.Get(), row, "writer_ready_ms"));
    observation.consume_ms = std::stod(Column(result.Get(), row, "consume_ms"));
    observation.created_at = Column(result.Get(), row, "created_at");
    observation.writer_ready_at = Column(result.Get(), row, "writer_ready_at");
    observation.consumed_at = Column(result.Get(), row, "consumed_at");
    observation.endpoints_json = Column(result.Get(), row, "endpoints_json");
    if (has_plan) {
      for (const auto& stage : plan.stages()) {
        for (const auto& spec : stage.inputs()) {
          if (spec.exchange_id() != observation.exchange_id) continue;
          switch (spec.kind()) {
            case hyleon::dag::v1::EXCHANGE_KIND_GATHER: observation.kind = "GATHER"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_SINGLE: observation.kind = "SINGLE"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_BROADCAST: observation.kind = "BROADCAST"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_REDISTRIBUTE: observation.kind = "REDISTRIBUTE"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_LOCAL: observation.kind = "LOCAL"; break;
            default: observation.kind = "UNSPECIFIED"; break;
          }
          switch (spec.partitioning().type()) {
            case hyleon::dag::v1::PARTITIONING_UNPARTITIONED: observation.partitioning = "UNPARTITIONED"; break;
            case hyleon::dag::v1::PARTITIONING_FRAGMENT: observation.partitioning = "FRAGMENT"; break;
            case hyleon::dag::v1::PARTITIONING_HASH: observation.partitioning = "HASH"; break;
            case hyleon::dag::v1::PARTITIONING_RANGE: observation.partitioning = "RANGE"; break;
            case hyleon::dag::v1::PARTITIONING_LIST: observation.partitioning = "LIST"; break;
            case hyleon::dag::v1::PARTITIONING_ROUND_ROBIN: observation.partitioning = "ROUND_ROBIN"; break;
            case hyleon::dag::v1::PARTITIONING_DIRECTED: observation.partitioning = "DIRECTED"; break;
            default: observation.partitioning = "UNSPECIFIED"; break;
          }
          observation.transport = spec.transport() == hyleon::dag::v1::EXCHANGE_TRANSPORT_ARROW_FLIGHT
                                      ? "arrow_flight"
                                      : "unspecified";
        }
        for (const auto& spec : stage.outputs()) {
          if (spec.exchange_id() != observation.exchange_id) continue;
          switch (spec.kind()) {
            case hyleon::dag::v1::EXCHANGE_KIND_GATHER: observation.kind = "GATHER"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_SINGLE: observation.kind = "SINGLE"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_BROADCAST: observation.kind = "BROADCAST"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_REDISTRIBUTE: observation.kind = "REDISTRIBUTE"; break;
            case hyleon::dag::v1::EXCHANGE_KIND_LOCAL: observation.kind = "LOCAL"; break;
            default: observation.kind = "UNSPECIFIED"; break;
          }
          switch (spec.partitioning().type()) {
            case hyleon::dag::v1::PARTITIONING_UNPARTITIONED: observation.partitioning = "UNPARTITIONED"; break;
            case hyleon::dag::v1::PARTITIONING_FRAGMENT: observation.partitioning = "FRAGMENT"; break;
            case hyleon::dag::v1::PARTITIONING_HASH: observation.partitioning = "HASH"; break;
            case hyleon::dag::v1::PARTITIONING_RANGE: observation.partitioning = "RANGE"; break;
            case hyleon::dag::v1::PARTITIONING_LIST: observation.partitioning = "LIST"; break;
            case hyleon::dag::v1::PARTITIONING_ROUND_ROBIN: observation.partitioning = "ROUND_ROBIN"; break;
            case hyleon::dag::v1::PARTITIONING_DIRECTED: observation.partitioning = "DIRECTED"; break;
            default: observation.partitioning = "UNSPECIFIED"; break;
          }
          observation.transport = spec.transport() == hyleon::dag::v1::EXCHANGE_TRANSPORT_ARROW_FLIGHT
                                      ? "arrow_flight"
                                      : "unspecified";
        }
      }
    }
    observations.push_back(std::move(observation));
  }
  return observations;
}

void DagStore::UpdateStageState(const std::string& plan_id, const std::string& stage_id,
                                const std::string& state) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {state.c_str(), plan_id.c_str(), stage_id.c_str()};
  const char* sql =
      "UPDATE hyleon_dag_stage AS s SET state=$1, updated_at=now(), "
      "ready_at=CASE WHEN $1='READY' THEN coalesce(s.ready_at, now()) ELSE s.ready_at END, "
      "started_at=CASE WHEN $1='RUNNING' THEN coalesce(s.started_at, "
      "  (SELECT min(t.started_at) FROM hyleon_dag_task t WHERE t.plan_id=s.plan_id "
      "   AND t.stage_id=s.stage_id AND t.started_at IS NOT NULL), now()) ELSE s.started_at END, "
      "finished_at=CASE WHEN $1 IN ('SUCCEEDED','FAILED','CANCELLED') THEN coalesce(s.finished_at, "
      "  (SELECT max(t.finished_at) FROM hyleon_dag_task t WHERE t.plan_id=s.plan_id "
      "   AND t.stage_id=s.stage_id AND t.finished_at IS NOT NULL), now()) ELSE s.finished_at END "
      "WHERE s.plan_id=$2 AND s.stage_id=$3";
  impl_->ExecParams(sql, v, "update stage state");
}

void DagStore::QueueTask(const std::string& task_id, const std::string& payload_proto) {
  const std::lock_guard lock(impl_->mutex);
  const std::string payload_hex = HexEncode(payload_proto);
  const std::vector<const char*> v = {payload_hex.c_str(), task_id.c_str()};
  impl_->ExecParams(
      "UPDATE hyleon_dag_task SET payload_proto=$1::bytea, state='QUEUED', queued_at=now(), "
      "attempt=0, worker_pod=NULL, lease_expires_at=NULL, started_at=NULL, finished_at=NULL "
      "WHERE task_id=$2 AND state='PENDING'",
      v, "queue task");
}

void DagStore::UpdateExchangeState(const std::string& plan_id, const std::string& exchange_id,
                                   const std::string& state) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {state.c_str(), plan_id.c_str(), exchange_id.c_str()};
  const char* sql =
      "UPDATE hyleon_dag_exchange SET state=$1, updated_at=now(), "
      "writer_ready_at=CASE WHEN $1='WRITER_READY' THEN coalesce(writer_ready_at, now()) ELSE writer_ready_at END, "
      "consumed_at=CASE WHEN $1='CONSUMED' THEN coalesce(consumed_at, now()) ELSE consumed_at END "
      "WHERE plan_id=$2 AND exchange_id=$3";
  impl_->ExecParams(sql, v, "update exchange state");
}

void DagStore::UpdateQueryState(const std::string& query_id, const std::string& state,
                                const std::string& current_stage, int tasks_done,
                                const std::string& metrics_json, const std::string& error_sqlstate,
                                const std::string& error_message) {
  const std::lock_guard lock(impl_->mutex);
  const std::string done = std::to_string(tasks_done);
  const char* null_placeholder = nullptr;
  const std::vector<const char*> v = {
      state.c_str(), current_stage.c_str(), done.c_str(),
      metrics_json.empty() ? static_cast<const char*>(nullptr) : metrics_json.c_str(),
      error_sqlstate.empty() ? static_cast<const char*>(nullptr) : error_sqlstate.c_str(),
      error_message.empty() ? static_cast<const char*>(nullptr) : error_message.c_str(),
      query_id.c_str()};
  (void)null_placeholder;
  impl_->ExecParams(
      "UPDATE hyleon_query SET state=$1, current_stage=$2, tasks_done=$3::int, metrics_json=$4, "
      "error_sqlstate=$5, error_message=$6, finished_at=CASE WHEN $1 IN "
      "('SUCCEEDED','FAILED','CANCELLED') THEN now() ELSE finished_at END, "
      "started_at=coalesce(started_at, now()), updated_at=now() WHERE query_id=$7",
      v, "update query state");
}

void DagStore::UpdatePlanState(const std::string& plan_id, const std::string& state,
                               const std::string& metrics_json) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {
      state.c_str(), metrics_json.empty() ? static_cast<const char*>(nullptr) : metrics_json.c_str(),
      plan_id.c_str()};
  impl_->ExecParams(
      "UPDATE hyleon_query SET state=$1, metrics_json=$2, updated_at=now(), "
      "started_at=coalesce(started_at, now()), "
      "finished_at=CASE WHEN $1 IN ('SUCCEEDED','FAILED','CANCELLED') THEN now() ELSE finished_at END "
      "WHERE plan_id=$3",
      v, "update plan state");
}

void DagStore::FailStageTasks(const std::string& plan_id, const std::string& stage_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {plan_id.c_str(), stage_id.c_str()};
  impl_->ExecParams(
      "UPDATE hyleon_dag_task SET state='CANCELLED', finished_at=now(), error_message=coalesce(error_message,'cancelled by failed stage') "
      "WHERE plan_id=$1 AND stage_id=$2 AND state IN ('PENDING','QUEUED')",
      v, "cancel failed stage tasks");
}

void DagStore::RequeueFailedTask(const std::string& task_id) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {task_id.c_str()};
  impl_->ExecParams(
      "UPDATE hyleon_dag_task SET state='QUEUED', worker_pod=NULL, lease_expires_at=NULL, "
      "started_at=NULL, finished_at=NULL, queued_at=now(), error_message=NULL, error_sqlstate=NULL "
      "WHERE task_id=$1 AND state='FAILED'",
      v, "requeue failed task");
}

std::vector<DagTaskRecord> DagStore::ListRunningTasks() {
  const std::lock_guard lock(impl_->mutex);
  PgResult result = impl_->Query("SELECT * FROM hyleon_dag_task WHERE state='RUNNING'",
                                  "list running tasks");
  std::vector<DagTaskRecord> tasks;
  for (int row = 0; row < PQntuples(result.Get()); ++row) tasks.push_back(ReadTaskRow(result.Get(), row));
  return tasks;
}

bool DagStore::RequeueTask(const std::string& task_id, int attempt, const std::string& worker_pod) {
  const std::lock_guard lock(impl_->mutex);
  const std::string attempt_text = std::to_string(attempt);
  const std::vector<const char*> v = {task_id.c_str(), attempt_text.c_str(), worker_pod.c_str()};
  PgResult result = impl_->Query(
      "UPDATE hyleon_dag_task SET state='QUEUED', worker_pod=NULL, lease_expires_at=NULL, "
      "started_at=NULL, finished_at=NULL, queued_at=now() "
      "WHERE task_id=$1 AND attempt=$2::int AND worker_pod=$3 AND state='RUNNING' RETURNING task_id",
      v, PGRES_TUPLES_OK, "requeue running task");
  return PQntuples(result.Get()) == 1;
}

int64_t DagStore::CountQueuedTasks() {
  const std::lock_guard lock(impl_->mutex);
  PgResult result = impl_->Query("SELECT count(*) AS n FROM hyleon_dag_task WHERE state='QUEUED'",
                                  "count queued tasks");
  return std::stoll(Column(result.Get(), 0, "n"));
}

std::optional<DagTaskRecord> DagStore::ClaimTask(const std::string& worker_pod, int lease_seconds) {
  const std::lock_guard lock(impl_->mutex);
  const std::string lease_text = std::to_string(lease_seconds);
  const std::vector<const char*> v = {worker_pod.c_str(), lease_text.c_str()};
  PgResult result = impl_->Query(
      "WITH picked AS (SELECT task_id FROM hyleon_dag_task WHERE state='QUEUED' "
      "ORDER BY created_at, task_id FOR UPDATE SKIP LOCKED LIMIT 1) "
      "UPDATE hyleon_dag_task AS t SET state='RUNNING', worker_pod=$1, attempt=t.attempt+1, "
      "started_at=now(), lease_expires_at=now()+($2::int * interval '1 second') "
      "FROM picked WHERE t.task_id=picked.task_id AND t.state='QUEUED' RETURNING t.*",
      v, PGRES_TUPLES_OK, "claim queued task");
  if (PQntuples(result.Get()) != 1) return std::nullopt;
  return ReadTaskRow(result.Get(), 0);
}

bool DagStore::CommitTaskResult(const DagTaskRecord& task,
                                const hyleon::dag::v1::TaskResult& result) {
  const std::lock_guard lock(impl_->mutex);
  std::string serialized;
  result.SerializeToString(&serialized);
  const std::string result_hex = HexEncode(serialized);
  const std::string state = result.ok() ? "SUCCEEDED" : "FAILED";
  const std::string rows = std::to_string(result.rows_processed());
  const std::string bytes = std::to_string(result.bytes_written());
  const std::string attempt = std::to_string(task.attempt);
  impl_->Exec("BEGIN", "begin commit task result");
  try {
    const std::vector<const char*> v = {
        state.c_str(),
        result_hex.c_str(),
        result.result_uri().empty() ? static_cast<const char*>(nullptr) : result.result_uri().c_str(),
        result.metrics_json().empty() ? static_cast<const char*>(nullptr) : result.metrics_json().c_str(),
        rows.c_str(),
        bytes.c_str(),
        result.error_sqlstate().empty() ? static_cast<const char*>(nullptr) : result.error_sqlstate().c_str(),
        result.error_message().empty() ? static_cast<const char*>(nullptr) : result.error_message().c_str(),
        task.task_id.c_str(), attempt.c_str(), task.worker_pod.c_str()};
    PgResult update = impl_->Query(
        "UPDATE hyleon_dag_task SET state=$1, result_proto=$2::bytea, result_uri=$3, metrics_json=$4, "
        "rows_processed=$5::bigint, bytes_written=$6::bigint, error_sqlstate=$7, error_message=$8, "
        "finished_at=now(), lease_expires_at=NULL "
        "WHERE task_id=$9 AND attempt=$10::int AND worker_pod=$11 AND state='RUNNING' RETURNING task_id",
        v, PGRES_TUPLES_OK, "commit task result");
    if (PQntuples(update.Get()) != 1) {
      impl_->Exec("ROLLBACK", "rollback stale task result");
      return false;
    }
    if (result.ok()) {
      for (const auto& endpoint : result.output_endpoints()) {
        std::string ticket;
        endpoint.ticket().SerializeToString(&ticket);
        const std::string ticket_hex = HexEncode(ticket);
        const std::string schema_hex = HexEncode(endpoint.arrow_schema_ipc());
        const std::string port = std::to_string(endpoint.port());
        const std::string endpoint_attempt = std::to_string(endpoint.attempt());
        const std::string lease_epoch = std::to_string(endpoint.lease_epoch());
        const std::vector<const char*> ev = {
            endpoint.exchange_id().c_str(), endpoint.writer_task_id().c_str(),
            endpoint_attempt.c_str(), endpoint.host().c_str(), port.c_str(), ticket_hex.c_str(),
            schema_hex.c_str(), lease_epoch.c_str()};
        impl_->ExecParams(
            "INSERT INTO hyleon_dag_exchange_endpoint(exchange_id, writer_task_id, attempt, host, port, "
            "ticket_proto, arrow_schema_ipc, state, lease_epoch, expires_at) "
            "VALUES($1,$2,$3::int,$4,$5::int,$6::bytea,$7::bytea,'READY',$8::bigint,now()+interval '600 seconds') "
            "ON CONFLICT (exchange_id, writer_task_id, attempt) DO UPDATE SET host=EXCLUDED.host, "
            "port=EXCLUDED.port, ticket_proto=EXCLUDED.ticket_proto, state='READY', "
            "expires_at=EXCLUDED.expires_at",
            ev, "insert exchange endpoint");
      }
    }
    impl_->Exec("COMMIT", "commit task result transaction");
    return true;
  } catch (...) {
    try { impl_->Exec("ROLLBACK", "rollback task result transaction"); } catch (...) {}
    throw;
  }
}

}  // namespace hyleon::server
