#include "hyleon/server/dag_store.hpp"

#include <libpq-fe.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

std::string ArrayLiteral(const std::vector<std::string>& values) {
  if (values.empty()) return "{}";
  std::string out = "{";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.push_back('"');
    for (const char ch : values[i]) {
      if (ch == '"' || ch == '\\') out.push_back('\\');
      out.push_back(ch);
    }
    out.push_back('"');
  }
  out.push_back('}');
  return out;
}

std::vector<std::string> ParseArray(std::string_view value) {
  std::vector<std::string> out;
  if (value.empty() || value == "{}") return out;
  if (value.front() == '{') value.remove_prefix(1);
  if (!value.empty() && value.back() == '}') value.remove_suffix(1);
  std::string current;
  bool quoted = false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const char ch = value[i];
    if (quoted) {
      if (ch == '\\' && i + 1 < value.size()) {
        current.push_back(value[++i]);
      } else if (ch == '"') {
        quoted = false;
      } else {
        current.push_back(ch);
      }
    } else if (ch == '"') {
      quoted = true;
    } else if (ch == ',') {
      out.push_back(current);
      current.clear();
    } else {
      current.push_back(ch);
    }
  }
  if (!current.empty() || !value.empty()) out.push_back(current);
  return out;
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
  const char* const sql = R"SQL(
CREATE TABLE IF NOT EXISTS hyleon_query (
  query_id TEXT PRIMARY KEY,
  plan_id TEXT NOT NULL,
  execution_mode TEXT NOT NULL DEFAULT 'distributed',
  state TEXT NOT NULL,
  command TEXT NOT NULL DEFAULT '',
  sql_text TEXT NOT NULL DEFAULT '',
  user_name TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  pg_backend_pid INTEGER NOT NULL DEFAULT 0,
  cancel_requested BOOLEAN NOT NULL DEFAULT FALSE,
  current_stage TEXT,
  stage_count INTEGER NOT NULL DEFAULT 0,
  tasks_total INTEGER NOT NULL DEFAULT 0,
  tasks_done INTEGER NOT NULL DEFAULT 0,
  metrics_json TEXT,
  error_sqlstate TEXT,
  error_message TEXT,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  started_at TIMESTAMPTZ,
  finished_at TIMESTAMPTZ
);
CREATE TABLE IF NOT EXISTS hyleon_dag_plan (
  plan_id TEXT PRIMARY KEY,
  query_id TEXT NOT NULL,
  plan_kind TEXT NOT NULL,
  state TEXT NOT NULL,
  table_id BIGINT NOT NULL DEFAULT 0,
  base_dataset_version BIGINT NOT NULL DEFAULT 0,
  base_tsn BIGINT NOT NULL DEFAULT 0,
  execution_mode TEXT NOT NULL DEFAULT 'distributed',
  scenario_spec_type_url TEXT NOT NULL DEFAULT '',
  scenario_spec_proto BYTEA,
  plan_proto BYTEA NOT NULL,
  metrics_json TEXT,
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
  depends_on_stage_ids TEXT[] NOT NULL DEFAULT '{}',
  input_exchange_proto BYTEA,
  output_exchange_proto BYTEA,
  operator_dag_proto BYTEA,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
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
  spec_proto BYTEA NOT NULL,
  state TEXT NOT NULL,
  writer_tasks TEXT[] NOT NULL DEFAULT '{}',
  reader_tasks TEXT[] NOT NULL DEFAULT '{}',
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
DROP VIEW IF EXISTS hyleon_query_status;
DROP VIEW IF EXISTS hyleon_query_stages;
DROP VIEW IF EXISTS hyleon_query_tasks;
DROP VIEW IF EXISTS hyleon_query_exchanges;
CREATE VIEW hyleon_query_status AS
SELECT q.query_id, q.plan_id, q.state, q.command, q.current_stage, q.stage_count,
       q.tasks_total, q.tasks_done,
       q.created_at, q.started_at, q.finished_at,
       EXTRACT(EPOCH FROM (COALESCE(q.finished_at, now()) - q.started_at)) * 1000 AS duration_ms,
       q.error_sqlstate, q.error_message, p.plan_kind, p.table_id
FROM hyleon_query q JOIN hyleon_dag_plan p ON p.plan_id = q.plan_id;
CREATE VIEW hyleon_query_stages AS
SELECT p.query_id, s.plan_id, s.stage_id, s.stage_no, s.kind, s.name, s.state, s.task_count,
       s.depends_on_stage_ids, s.created_at, s.ready_at, s.started_at, s.finished_at,
       EXTRACT(EPOCH FROM (s.finished_at - s.started_at)) * 1000 AS execution_ms,
       EXTRACT(EPOCH FROM (s.finished_at - s.ready_at)) * 1000 AS elapsed_ms
FROM hyleon_dag_stage s JOIN hyleon_dag_plan p ON p.plan_id = s.plan_id;
CREATE VIEW hyleon_query_tasks AS
SELECT t.task_id, t.query_id, t.plan_id, t.stage_id, t.operator_name, t.partition_key, t.state,
       t.attempt, t.worker_pod, t.rows_processed, t.bytes_written, t.created_at, t.queued_at,
       t.started_at, t.finished_at,
       EXTRACT(EPOCH FROM (t.finished_at - t.started_at)) * 1000 AS duration_ms,
       t.error_sqlstate, t.error_message
FROM hyleon_dag_task t;
CREATE VIEW hyleon_query_exchanges AS
SELECT x.exchange_id, p.query_id, x.plan_id, x.from_stage, x.to_stage, x.state, x.created_at,
       x.writer_ready_at, x.consumed_at,
       EXTRACT(EPOCH FROM (x.writer_ready_at - x.created_at)) * 1000 AS writer_ready_ms,
       EXTRACT(EPOCH FROM (x.consumed_at - x.writer_ready_at)) * 1000 AS consume_ms
FROM hyleon_dag_exchange x JOIN hyleon_dag_plan p ON p.plan_id = x.plan_id;
)SQL";
  impl_->Exec(sql, "initialize DAG metadata tables");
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
  const std::string query_bytes_hex = HexEncode(final_plan_proto);
  const std::string scenario_bytes_hex = HexEncode(plan.scenario_spec());
  int total_tasks = 0;
  for (const auto& stage : plan.stages()) total_tasks += static_cast<int>(stage.tasks_size());
  const std::string stage_count = std::to_string(plan.stages_size());
  const std::string total_tasks_text = std::to_string(total_tasks);
  const std::string table_id = std::to_string(request.table_id);
  const std::string base_version = std::to_string(request.base_dataset_version);
  const std::string base_tsn = std::to_string(request.base_tsn);
  const std::string pid = std::to_string(request.pg_backend_pid);
  const std::string plan_kind = PlanKindName(plan.plan_kind());
  const std::string plan_kind_const = plan_kind;

  impl_->Exec("BEGIN", "begin create plan");
  try {
    {
      const std::vector<const char*> v = {
          query_id.c_str(), plan_id.c_str(), "distributed", "RUNNING", request.command.c_str(),
          request.sql_text.c_str(), request.user_name.c_str(), request.session_id.c_str(),
          pid.c_str(), stage_count.c_str(), total_tasks_text.c_str()};
      impl_->ExecParams(
          "INSERT INTO hyleon_query(query_id, plan_id, execution_mode, state, command, sql_text, "
          "user_name, session_id, pg_backend_pid, current_stage, stage_count, tasks_total, "
          "started_at) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9::int,NULL,$10::int,$11::int,now())",
          v, "insert query record");
    }
    {
      const std::vector<const char*> v = {
          plan_id.c_str(), query_id.c_str(), plan_kind_const.c_str(), "RUNNING",
          table_id.c_str(), base_version.c_str(), base_tsn.c_str(), "distributed",
          plan.scenario_spec_type_url().c_str(), scenario_bytes_hex.c_str(),
          query_bytes_hex.c_str()};
      impl_->ExecParams(
          "INSERT INTO hyleon_dag_plan(plan_id, query_id, plan_kind, state, table_id, "
          "base_dataset_version, base_tsn, execution_mode, scenario_spec_type_url, "
          "scenario_spec_proto, plan_proto, started_at) "
          "VALUES($1,$2,$3,$4,$5::bigint,$6::bigint,$7::bigint,$8,$9,$10::bytea,$11::bytea,now())",
          v, "insert plan record");
    }
    for (const auto& stage : plan.stages()) {
      std::string operator_dag_bytes;
      stage.operator_dag().SerializeToString(&operator_dag_bytes);
      std::string input_bytes;
      if (stage.inputs_size() > 0) stage.inputs(0).SerializeToString(&input_bytes);
      std::string output_bytes;
      if (stage.outputs_size() > 0) stage.outputs(0).SerializeToString(&output_bytes);
      const std::string operator_hex = HexEncode(operator_dag_bytes);
      const std::string input_hex = HexEncode(input_bytes);
      const std::string output_hex = HexEncode(output_bytes);
      const std::string depends = ArrayLiteral(
          std::vector<std::string>(stage.depends_on_stage_ids().begin(), stage.depends_on_stage_ids().end()));
      const std::string stage_task_count = std::to_string(stage.tasks_size());
      const std::string stage_kind = StageKindName(stage.stage_kind());
      const std::string stage_no = std::to_string(stage.stage_no());
      const std::vector<const char*> sv = {
          plan_id.c_str(), stage.stage_id().c_str(), stage_no.c_str(), stage_kind.c_str(),
          stage.name().c_str(), "PENDING", stage_task_count.c_str(), depends.c_str(),
          input_hex.c_str(), output_hex.c_str(), operator_hex.c_str()};
      impl_->ExecParams(
          "INSERT INTO hyleon_dag_stage(plan_id, stage_id, stage_no, kind, name, state, task_count, "
          "depends_on_stage_ids, input_exchange_proto, output_exchange_proto, operator_dag_proto) "
          "VALUES($1,$2,$3::int,$4,$5,$6,$7::int,$8::text[],$9::bytea,$10::bytea,$11::bytea)",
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
        std::string spec_bytes;
        spec.SerializeToString(&spec_bytes);
        const std::string spec_hex = HexEncode(spec_bytes);
        const std::string from_stage = spec.from_stage().empty() ? stage.stage_id() : spec.from_stage();
        const std::string to_stage = spec.to_stage().empty() ? stage.stage_id() : spec.to_stage();
        std::vector<std::string> writers;
        std::vector<std::string> readers;
        for (const auto& other : plan.stages()) {
          if (other.stage_id() == from_stage) {
            for (const auto& t : other.tasks()) writers.push_back(t.task_id());
          }
          if (other.stage_id() == to_stage) {
            for (const auto& t : other.tasks()) readers.push_back(t.task_id());
          }
        }
        const std::string w = ArrayLiteral(writers);
        const std::string r = ArrayLiteral(readers);
        const std::vector<const char*> ev = {
            spec.exchange_id().c_str(), plan_id.c_str(), from_stage.c_str(), to_stage.c_str(),
            spec_hex.c_str(), w.c_str(), r.c_str()};
        impl_->ExecParams(
            "INSERT INTO hyleon_dag_exchange(exchange_id, plan_id, from_stage, to_stage, spec_proto, "
            "state, writer_tasks, reader_tasks) VALUES($1,$2,$3,$4,$5::bytea,'PENDING',$6::text[],$7::text[]) "
            "ON CONFLICT (exchange_id) DO NOTHING",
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
      "SELECT p.plan_id, p.query_id, p.state, p.plan_proto, p.scenario_spec_proto "
      "FROM hyleon_dag_plan p JOIN hyleon_query q ON q.query_id=p.query_id "
      "WHERE q.state='RUNNING' AND p.state='RUNNING' ORDER BY q.created_at", "list running plans");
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
      "SELECT plan_id, stage_id, stage_no, kind, name, state, task_count, depends_on_stage_ids, "
      "input_exchange_proto, output_exchange_proto, operator_dag_proto "
      "FROM hyleon_dag_stage WHERE plan_id=$1 ORDER BY stage_no", v, PGRES_TUPLES_OK, "list stages");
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
    stage.depends_on_stage_ids = ParseArray(Column(result.Get(), row, "depends_on_stage_ids"));
    stage.input_exchange_proto = SqlBytes(result.Get(), row, "input_exchange_proto");
    stage.output_exchange_proto = SqlBytes(result.Get(), row, "output_exchange_proto");
    stage.operator_dag_proto = SqlBytes(result.Get(), row, "operator_dag_proto");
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
      "SELECT exchange_id, plan_id, from_stage, to_stage, spec_proto, state, writer_tasks, reader_tasks "
      "FROM hyleon_dag_exchange WHERE plan_id=$1 ORDER BY exchange_id", v, PGRES_TUPLES_OK,
      "list exchanges");
  std::vector<DagExchangeRecord> exchanges;
  for (int row = 0; row < PQntuples(result.Get()); ++row) {
    DagExchangeRecord ex;
    ex.exchange_id = Column(result.Get(), row, "exchange_id");
    ex.plan_id = Column(result.Get(), row, "plan_id");
    ex.from_stage = Column(result.Get(), row, "from_stage");
    ex.to_stage = Column(result.Get(), row, "to_stage");
    ex.spec_proto = SqlBytes(result.Get(), row, "spec_proto");
    ex.state = Column(result.Get(), row, "state");
    ex.writer_tasks = ParseArray(Column(result.Get(), row, "writer_tasks"));
    ex.reader_tasks = ParseArray(Column(result.Get(), row, "reader_tasks"));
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
      "started_at=coalesce(started_at, now()) WHERE query_id=$7",
      v, "update query state");
}

void DagStore::UpdatePlanState(const std::string& plan_id, const std::string& state,
                               const std::string& metrics_json) {
  const std::lock_guard lock(impl_->mutex);
  const std::vector<const char*> v = {
      state.c_str(), metrics_json.empty() ? static_cast<const char*>(nullptr) : metrics_json.c_str(),
      plan_id.c_str()};
  impl_->ExecParams(
      "UPDATE hyleon_dag_plan SET state=$1, metrics_json=$2, updated_at=now(), "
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
