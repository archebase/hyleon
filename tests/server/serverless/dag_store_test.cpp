#include "catch.hpp"
#include "hyleon/common/dag_ids.hpp"
#include "hyleon/server/dag_store.hpp"

#include <libpq-fe.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <vector>

using namespace hyleon::server;
using namespace hyleon::dag::v1;

namespace {

std::string TestDsn() {
  const char* const environment = std::getenv("HYLEON_METADATA_TEST_DSN");
  return environment != nullptr ? std::string(environment) : std::string();
}

std::string QuoteConninfo(const std::string& value) {
  std::string quoted = "'";
  for (const char character : value) {
    if (character == '\'' || character == '\\') quoted.push_back('\\');
    quoted.push_back(character);
  }
  quoted.push_back('\'');
  return quoted;
}

std::string WithSearchPath(const std::string& dsn, const std::string& schema) {
  char* error = nullptr;
  PQconninfoOption* parsed = PQconninfoParse(dsn.c_str(), &error);
  if (parsed == nullptr) {
    const std::string message = error != nullptr ? error : "cannot parse DSN";
    if (error != nullptr) PQfreemem(error);
    throw std::runtime_error(message);
  }
  std::string rewritten;
  std::string options;
  for (PQconninfoOption* option = parsed; option->keyword != nullptr; ++option) {
    if (option->val == nullptr) continue;
    if (std::string(option->keyword) == "options") {
      options = option->val;
      continue;
    }
    rewritten += option->keyword;
    rewritten += '=';
    rewritten += QuoteConninfo(option->val);
    rewritten += ' ';
  }
  PQconninfoFree(parsed);
  if (!options.empty()) options += ' ';
  options += "-c search_path=" + schema;
  rewritten += "options=" + QuoteConninfo(options);
  return rewritten;
}

void ExecuteDsn(const std::string& dsn, const std::string& sql) {
  PGconn* connection = PQconnectdb(dsn.c_str());
  if (connection == nullptr || PQstatus(connection) != CONNECTION_OK) {
    const std::string message = connection != nullptr ? PQerrorMessage(connection) : "null";
    if (connection != nullptr) PQfinish(connection);
    throw std::runtime_error(message);
  }
  PGresult* result = PQexec(connection, sql.c_str());
  const bool ok = result != nullptr && PQresultStatus(result) == PGRES_COMMAND_OK;
  const std::string message = ok ? std::string() : PQerrorMessage(connection);
  if (result != nullptr) PQclear(result);
  PQfinish(connection);
  if (!ok) throw std::runtime_error(message);
}

class TestSchema {
public:
  TestSchema(const std::string& dsn, const std::string& schema)
      : admin_dsn_(dsn), schema_(schema), dsn_(WithSearchPath(dsn, schema)) {
    ExecuteDsn(admin_dsn_, "CREATE SCHEMA " + schema_);
  }
  ~TestSchema() {
    try {
      ExecuteDsn(admin_dsn_, "DROP SCHEMA " + schema_ + " CASCADE");
    } catch (...) {
    }
  }
  const std::string& Dsn() const { return dsn_; }
  const std::string& Schema() const { return schema_; }

private:
  std::string admin_dsn_;
  std::string schema_;
  std::string dsn_;
};

DistributedPlan TestPlan() {
  DistributedPlan plan;
  plan.set_plan_id("plan-dag-store-test");
  plan.set_plan_kind(PLAN_KIND_ADD_INDEX);
  auto* stage1 = plan.add_stages();
  stage1->set_plan_id(plan.plan_id());
  stage1->set_stage_id("stage_1");
  stage1->set_stage_no(1);
  stage1->set_stage_kind(STAGE_KIND_EXECUTE);
  stage1->set_name("build_index_fragments");
  auto* spec = stage1->add_outputs();
  spec->set_exchange_id("ex-test");
  spec->set_kind(EXCHANGE_KIND_GATHER);
  spec->mutable_partitioning()->set_type(PARTITIONING_UNPARTITIONED);
  spec->set_transport(EXCHANGE_TRANSPORT_ARROW_FLIGHT);
  spec->set_delivery(EXCHANGE_DELIVERY_MATERIALIZE);
  spec->set_barrier(true);
  spec->set_from_stage("stage_1");
  spec->set_to_stage("stage_2");
  auto* dag = stage1->mutable_operator_dag();
  dag->set_root_operator_id("writer");
  auto* writer = dag->add_nodes();
  writer->set_id("writer");
  writer->set_name("ExchangeWriter");
  auto* task = stage1->add_tasks();
  task->set_task_id("task-1");
  task->set_operator_name("LanceIndexBuild");
  auto* stage2 = plan.add_stages();
  stage2->set_plan_id(plan.plan_id());
  stage2->set_stage_id("stage_2");
  stage2->set_stage_no(2);
  stage2->set_stage_kind(STAGE_KIND_FINALIZE);
  stage2->set_name("finalize_index");
  stage2->add_depends_on_stage_ids("stage_1");
  *stage2->add_inputs() = *spec;
  auto* task2 = stage2->add_tasks();
  task2->set_task_id("task-2");
  task2->set_operator_name("LanceIndexFinalize");
  return plan;
}

}

TEST_CASE("DagStore persists minimal query plan stage task and exchange state",
          "[dag_store]") {
  const std::string dsn = TestDsn();
  if (dsn.empty()) {
    WARN("set HYLEON_METADATA_TEST_DSN to exercise the PostgreSQL DAG store");
    return;
  }
  const std::string suffix =
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  TestSchema schema(dsn, "dag_store_test_" + suffix);
  DagStore store(schema.Dsn());
  store.Initialize();
  hyleon::dag::PlanSubmitRequest request;
  request.command = "CREATE INDEX";
  request.sql_text = "CREATE INDEX test_idx ON public.events USING BTREE (id)";
  request.table_catalog = "hyleon";
  request.table_schema = "public";
  request.table_name = "events";
  request.table_id = 42;
  request.base_dataset_version = 7;
  auto plan = TestPlan();
  plan.set_plan_id("plan-dag-store-test-" + suffix);
  plan.SerializeToString(&request.plan_proto);
  const std::string query_id = store.CreatePlan(request, request.plan_proto);
  auto status = store.GetQueryStatus(query_id);
  REQUIRE((status.has_value()));
  REQUIRE((status->state == "RUNNING"));
  REQUIRE((store.ListRunningPlans().size() == 1));
  auto stages = store.ListStages(plan.plan_id());
  REQUIRE((stages.size() == 2));
  REQUIRE((stages[0].depends_on_stage_ids.empty()));
  REQUIRE((!stages[0].operator_dag_proto.empty()));
  auto exchanges = store.ListExchanges(plan.plan_id());
  REQUIRE((exchanges.size() == 1));
  REQUIRE((exchanges[0].writer_tasks.size() == 1));
  REQUIRE((exchanges[0].writer_tasks[0] == "task-1"));
  REQUIRE((exchanges[0].reader_tasks.size() == 1));

  auto tasks = store.ListTasks(plan.plan_id());
  REQUIRE((tasks.size() == 2));
  const auto& first = tasks.front();
  store.QueueTask(first.task_id, first.payload_proto);
  REQUIRE((store.CountQueuedTasks() == 1));
  auto claimed = store.ClaimTask("worker-a", 60);
  REQUIRE((claimed.has_value()));
  REQUIRE((claimed->task_id == first.task_id));
  REQUIRE((claimed->attempt == 1));
  TaskResult result;
  result.set_task_id(first.task_id);
  result.set_ok(true);
  result.set_metrics_json("{\"rows\":1}");
  result.set_rows_processed(1);
  ExchangeEndpoint endpoint;
  endpoint.set_exchange_id("ex-test");
  endpoint.set_writer_task_id(first.task_id);
  endpoint.set_host("10.0.0.1");
  endpoint.set_port(1234);
  endpoint.set_attempt(1);
  endpoint.set_lease_epoch(1);
  endpoint.set_arrow_schema_ipc("schema");
  *result.add_output_endpoints() = endpoint;
  REQUIRE(store.CommitTaskResult(*claimed, result));
  auto endpoints = store.ListEndpoints(plan.plan_id());
  REQUIRE((endpoints.size() == 1));
  REQUIRE((endpoints[0].arrow_schema_ipc == "schema"));
  store.UpdateStageState(plan.plan_id(), "stage_1", "READY");
  store.UpdateStageState(plan.plan_id(), "stage_1", "SUCCEEDED");
  store.UpdateExchangeState(plan.plan_id(), "ex-test", "WRITER_READY");
  store.UpdateExchangeState(plan.plan_id(), "ex-test", "CONSUMED");
  store.UpdateQueryState(query_id, "SUCCEEDED", "", 1, "{\"ok\":true}", "", "");
  status = store.GetQueryStatus(query_id);
  REQUIRE((status.has_value()));
  REQUIRE((status->state == "SUCCEEDED"));
  REQUIRE((status->metrics_json == "{\"ok\":true}"));
  auto rows = store.ExplainAnalyzeRows(plan.plan_id());
  REQUIRE((!rows.empty()));
  auto queries = store.ObserveQueries();
  REQUIRE((!queries.empty()));
  auto observedStages = store.ObserveStages(query_id);
  REQUIRE((observedStages.size() == 2));
  REQUIRE((observedStages[0].operator_tree.find("ExchangeWriter") != std::string::npos));
  auto observedTasks = store.ObserveTasks(query_id);
  REQUIRE((observedTasks.size() == 2));
  auto observedExchanges = store.ObserveExchanges(query_id);
  REQUIRE((observedExchanges.size() == 1));
  REQUIRE((observedExchanges[0].kind == "GATHER"));
  REQUIRE((observedExchanges[0].partitioning == "UNPARTITIONED"));
  REQUIRE((observedExchanges[0].transport == "arrow_flight"));
}

TEST_CASE("DagStore derives short hierarchical IDs from builder plan IDs", "[dag_store]") {
  const std::string dsn = TestDsn();
  if (dsn.empty()) {
    WARN("set HYLEON_METADATA_TEST_DSN to exercise the PostgreSQL DAG store");
    return;
  }
  const std::string suffix =
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  TestSchema schema(dsn, "dag_store_ids_" + suffix);
  DagStore store(schema.Dsn());
  store.Initialize();
  const std::string query = hyleon::common::GenerateQueryId();
  const std::string plan_id = hyleon::common::PlanIdForQuery(query);
  const std::string stage1 = hyleon::common::StageIdForQuery(query, 1);
  const std::string stage2 = hyleon::common::StageIdForQuery(query, 2);
  const std::string task1 = hyleon::common::TaskIdForStage(stage1, 1);
  const std::string task2 = hyleon::common::TaskIdForStage(stage2, 1);
  const std::string exchange = hyleon::common::ExchangeIdForQuery(query, 1);
  DistributedPlan plan;
  plan.set_plan_id(plan_id);
  auto* s1 = plan.add_stages();
  s1->set_plan_id(plan_id);
  s1->set_stage_id(stage1);
  s1->set_stage_no(1);
  s1->set_stage_kind(STAGE_KIND_EXECUTE);
  auto* spec = s1->add_outputs();
  spec->set_exchange_id(exchange);
  spec->set_kind(EXCHANGE_KIND_GATHER);
  spec->set_from_stage(stage1);
  spec->set_to_stage(stage2);
  auto* t1 = s1->add_tasks();
  t1->set_task_id(task1);
  t1->set_operator_name("LanceIndexBuild");
  auto* s2 = plan.add_stages();
  s2->set_plan_id(plan_id);
  s2->set_stage_id(stage2);
  s2->set_stage_no(2);
  s2->set_stage_kind(STAGE_KIND_FINALIZE);
  s2->add_depends_on_stage_ids(stage1);
  *s2->add_inputs() = *spec;
  auto* t2 = s2->add_tasks();
  t2->set_task_id(task2);
  t2->set_operator_name("LanceIndexFinalize");
  hyleon::dag::PlanSubmitRequest request;
  request.command = "CREATE INDEX";
  request.sql_text = "CREATE INDEX test_idx ON public.events USING BTREE (id)";
  plan.SerializeToString(&request.plan_proto);
  const std::string query_id = store.CreatePlan(request, request.plan_proto);
  REQUIRE((query_id == query));
  REQUIRE((query_id.size() == 12));
  auto status = store.GetQueryStatus(query_id);
  REQUIRE((status.has_value()));
  REQUIRE((status->plan_id == plan_id));
  auto stages = store.ListStages(plan_id);
  REQUIRE((stages.size() == 2));
  REQUIRE((stages[0].stage_id == stage1));
  REQUIRE((stages[0].depends_on_stage_ids.empty()));
  REQUIRE((stages[1].depends_on_stage_ids.size() == 1));
  REQUIRE((stages[1].depends_on_stage_ids[0] == stage1));
  auto tasks = store.ListTasks(plan_id);
  REQUIRE((tasks.size() == 2));
  REQUIRE((tasks[0].query_id == query));
  REQUIRE((tasks[0].task_id == task1));
  REQUIRE((tasks[1].task_id == task2));
  auto exchanges = store.ListExchanges(plan_id);
  REQUIRE((exchanges.size() == 1));
  REQUIRE((exchanges[0].exchange_id == exchange));
}
