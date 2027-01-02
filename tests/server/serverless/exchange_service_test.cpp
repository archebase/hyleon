#include "catch.hpp"
#include "hyleon/dag/exchange.hpp"
#include "hyleon/server/exchange_service.hpp"

#include <string>
#include <vector>

using namespace hyleon::dag;
using namespace hyleon::dag::v1;
using namespace hyleon::server;

TEST_CASE("ExchangeServer publishes Arrow IPC FlightData and GetFlightInfo schema",
          "[exchange_service]") {
  ExchangeServer server("127.0.0.1");
  server.Start();
  ArrowIpcBatch batch;
  batch.schema = "arrow-ipc-schema-message";
  batch.data_header = "arrow-ipc-record-batch-header";
  batch.data_body = "arrow-ipc-record-batch-body";
  batch.num_rows = 3;
  ExchangeEndpoint endpoint;
  std::string error;
  REQUIRE(server.Publish("ex-test", "writer-task", 1, 1, {batch}, 60, endpoint, error));
  REQUIRE((endpoint.exchange_id() == "ex-test"));
  REQUIRE((endpoint.writer_task_id() == "writer-task"));
  REQUIRE((endpoint.port() != 0));
  REQUIRE((endpoint.arrow_schema_ipc() == batch.schema));
  std::vector<ArrowIpcBatch> pulled;
  REQUIRE(server.Pull(endpoint, 3000, pulled, error));
  REQUIRE((pulled.size() == 1));
  REQUIRE((pulled[0].schema == batch.schema));
  REQUIRE((pulled[0].data_header == batch.data_header));
  REQUIRE((pulled[0].data_body == batch.data_body));
  server.Stop();
}

TEST_CASE("ExchangeServer rejects incomplete batches and unknown endpoints", "[exchange_service]") {
  ExchangeServer server("127.0.0.1");
  server.Start();
  ExchangeEndpoint endpoint;
  std::string error;
  ArrowIpcBatch incomplete;
  incomplete.schema = "schema";
  REQUIRE_FALSE(server.Publish("ex-empty", "writer", 1, 1, {}, 60, endpoint, error));
  REQUIRE((error.find("no Arrow IPC") != std::string::npos));
  REQUIRE_FALSE(server.Publish("ex-incomplete", "writer", 1, 1, {incomplete}, 60, endpoint, error));
  REQUIRE((error.find("incomplete") != std::string::npos));
  ExchangeEndpoint missing;
  missing.set_exchange_id("missing");
  missing.set_host("127.0.0.1");
  missing.set_port(server.Port());
  std::vector<ArrowIpcBatch> pulled;
  REQUIRE_FALSE(server.Pull(missing, 200, pulled, error));
  server.Stop();
}
