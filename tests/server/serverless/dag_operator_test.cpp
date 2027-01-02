#include "catch.hpp"
#include "hyleon/dag/operator.hpp"
#include "hyleon/sql/operators/exchange_operators.hpp"

#include <string>
#include <vector>

using namespace hyleon::dag;
using namespace hyleon::dag::v1;

namespace {

class FakeExchange final : public ExchangeRuntime {
public:
  bool Publish(const std::string& exchange_id, const std::string& writer_task_id,
               uint32_t attempt, uint64_t lease_epoch, const std::vector<ArrowIpcBatch>& batches,
               uint32_t lease_seconds, ExchangeEndpoint& out_endpoint, std::string& error) override {
    if (fail_publish) {
      error = "publish failed";
      return false;
    }
    published = batches;
    last_exchange_id = exchange_id;
    last_task_id = writer_task_id;
    last_attempt = attempt;
    last_lease_epoch = lease_epoch;
    last_lease_seconds = lease_seconds;
    out_endpoint.set_exchange_id(exchange_id);
    out_endpoint.set_writer_task_id(writer_task_id);
    out_endpoint.set_host("127.0.0.1");
    out_endpoint.set_port(9000);
    out_endpoint.set_attempt(attempt);
    out_endpoint.set_lease_epoch(lease_epoch);
    out_endpoint.set_arrow_schema_ipc(batches.front().schema);
    return true;
  }

  bool Pull(const ExchangeEndpoint& endpoint, uint32_t timeout_ms,
            std::vector<ArrowIpcBatch>& out_batches, std::string& error) override {
    (void)timeout_ms;
    if (fail_pull) {
      error = "pull failed";
      return false;
    }
    seen_exchange = endpoint.exchange_id();
    out_batches = pulled;
    return true;
  }

  bool fail_publish = false;
  bool fail_pull = false;
  std::vector<ArrowIpcBatch> published;
  std::vector<ArrowIpcBatch> pulled;
  std::string last_exchange_id;
  std::string last_task_id;
  uint32_t last_attempt = 0;
  uint64_t last_lease_epoch = 0;
  uint32_t last_lease_seconds = 0;
  std::string seen_exchange;
};

}

TEST_CASE("Operator DAG executes children before parents", "[dag_operator]") {
  RegisterOperator("TestLeaf", [](const OperatorExecution&, const std::vector<OperatorOutput>&) {
    OperatorOutput output;
    output.metrics_json = "leaf";
    output.rows_processed = 2;
    return output;
  });
  RegisterOperator("TestRoot", [](const OperatorExecution&,
                                  const std::vector<OperatorOutput>& children) {
    OperatorOutput output;
    output.ok = !children.empty() && children.front().metrics_json == "leaf";
    output.metrics_json = "root";
    output.rows_processed = children.empty() ? 0 : children.front().rows_processed + 1;
    return output;
  });
  OperatorDag dag;
  dag.set_root_operator_id("root");
  auto* root = dag.add_nodes();
  root->set_id("root");
  root->set_name("TestRoot");
  auto* leaf = dag.add_nodes();
  leaf->set_id("leaf");
  leaf->set_name("TestLeaf");
  auto* edge = dag.add_edges();
  edge->set_from("root");
  edge->set_to("leaf");
  OperatorExecution context;
  const OperatorOutput output = ExecuteOperatorDag(dag, context);
  REQUIRE((output.ok));
  REQUIRE((output.metrics_json == "root"));
  REQUIRE((output.rows_processed == 3));
}

TEST_CASE("Operator DAG reports missing registration and cycles", "[dag_operator]") {
  RegisterOperator("TestLeaf", [](const OperatorExecution&, const std::vector<OperatorOutput>&) {
    return OperatorOutput{};
  });
  OperatorDag missing;
  missing.set_root_operator_id("root");
  auto* node = missing.add_nodes();
  node->set_id("root");
  node->set_name("NoSuchOperator");
  auto result = ExecuteOperatorDag(missing, OperatorExecution{});
  REQUIRE((!result.ok));
  REQUIRE((result.error_sqlstate == "0A000"));

  OperatorDag cycle;
  cycle.set_root_operator_id("a");
  auto* a = cycle.add_nodes();
  a->set_id("a");
  a->set_name("TestLeaf");
  auto* b = cycle.add_nodes();
  b->set_id("b");
  b->set_name("TestLeaf");
  auto* e1 = cycle.add_edges();
  e1->set_from("a");
  e1->set_to("b");
  auto* e2 = cycle.add_edges();
  e2->set_from("b");
  e2->set_to("a");
  result = ExecuteOperatorDag(cycle, OperatorExecution{});
  REQUIRE((!result.ok));
  REQUIRE((result.error_message.find("cycle") != std::string::npos));
}

TEST_CASE("ExchangeWriter and ExchangeReader are DAG operators", "[dag_operator]") {
  hyleon::sql::RegisterExchangeOperators();
  RegisterOperator("TestProducer", [](const OperatorExecution&,
                                      const std::vector<OperatorOutput>&) {
    OperatorOutput output;
    ArrowIpcBatch batch;
    batch.schema = "schema";
    batch.data_header = "header";
    batch.data_body = "body";
    batch.num_rows = 1;
    output.batches.push_back(batch);
    output.metrics_json = "produced";
    output.rows_processed = 1;
    return output;
  });
  FakeExchange runtime;
  TaskPayload payload;
  payload.set_task_id("task-1");
  payload.set_attempt(1);
  auto* exchange = payload.add_output_exchanges();
  exchange->set_exchange_id("ex-1");
  exchange->set_kind(EXCHANGE_KIND_GATHER);
  OperatorDag dag;
  dag.set_root_operator_id("writer");
  auto* writer = dag.add_nodes();
  writer->set_id("writer");
  writer->set_name("ExchangeWriter");
  auto* producer = dag.add_nodes();
  producer->set_id("producer");
  producer->set_name("TestProducer");
  auto* edge = dag.add_edges();
  edge->set_from("writer");
  edge->set_to("producer");
  OperatorExecution execution;
  execution.payload = &payload;
  execution.exchange = &runtime;
  auto result = ExecuteOperatorDag(dag, execution);
  REQUIRE((result.ok));
  REQUIRE((result.output_endpoints.size() == 1));
  REQUIRE((runtime.last_exchange_id == "ex-1"));
  REQUIRE((runtime.last_attempt == 1));
  REQUIRE((runtime.published.size() == 1));
  REQUIRE((runtime.published[0].data_body == "body"));

  payload.clear_output_exchanges();
  auto* endpoint = payload.add_input_endpoints();
  endpoint->set_exchange_id("ex-2");
  endpoint->set_host("127.0.0.1");
  endpoint->set_port(9000);
  runtime.pulled = {runtime.published[0]};
  OperatorDag reader_dag;
  reader_dag.set_root_operator_id("reader");
  auto* reader = reader_dag.add_nodes();
  reader->set_id("reader");
  reader->set_name("ExchangeReader");
  execution.payload = &payload;
  auto reader_result = ExecuteOperatorDag(reader_dag, execution);
  REQUIRE((reader_result.ok));
  REQUIRE((reader_result.batches.size() == 1));
  REQUIRE((runtime.seen_exchange == "ex-2"));
}

TEST_CASE("ExchangeWriter fails clearly when no batch is produced", "[dag_operator]") {
  hyleon::sql::RegisterExchangeOperators();
  FakeExchange runtime;
  TaskPayload payload;
  payload.set_task_id("task-2");
  payload.set_attempt(1);
  auto* exchange = payload.add_output_exchanges();
  exchange->set_exchange_id("ex-3");
  exchange->set_kind(EXCHANGE_KIND_GATHER);
  OperatorDag dag;
  dag.set_root_operator_id("writer");
  auto* writer = dag.add_nodes();
  writer->set_id("writer");
  writer->set_name("ExchangeWriter");
  OperatorExecution execution;
  execution.payload = &payload;
  execution.exchange = &runtime;
  auto result = ExecuteOperatorDag(dag, execution);
  REQUIRE((!result.ok));
  REQUIRE((result.error_message.find("no input Arrow IPC") != std::string::npos));
}
