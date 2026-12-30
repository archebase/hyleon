#pragma once

#include "ai_mock_server.hpp"
#include "duckdb.hpp"
#include "hyleon/testing/plan_assertions.hpp"

#include <cstdint>
#include <string>
#include <vector>
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;

namespace hyleon::testing {

inline std::string AiTagSchema() {
  return R"('{"type":"object","properties":{"tag":{"type":"string"}},"required":["tag"],)"
         R"("additionalProperties":false}')";
}

inline std::string AiTinyPngSql() {
  return "from_base64('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ"
         "/pLvAAAAAElFTkSuQmCC')";
}

inline std::string AiBaseUrl(const MockAiServer& server) {
  return "http://127.0.0.1:" + std::to_string(server.Port()) + "/v1";
}

inline void SetupAiSession(PlanFixture& fixture, const MockAiServer& server) {
  auto& db = fixture.Db();
  Execute(db, "SET debug_verify_column_bindings=true");
  Execute(db, "CREATE SECRET openai (TYPE ai_provider, api_type 'openai', base_url " +
                  SqlLiteral(AiBaseUrl(server)) + ", api_key 'test-key')");
  Execute(db, "SET ai_model='mock-model'");
}

inline void SetupAiChatSession(PlanFixture& fixture, const MockAiServer& server) {
  auto& db = fixture.Db();
  Execute(db, "SET debug_verify_column_bindings=true");
  Execute(db, "CREATE SECRET chatprovider (TYPE ai_provider, api_type 'chat', base_url " +
                  SqlLiteral(AiBaseUrl(server)) + ", api_key 'test-key')");
  Execute(db, "SET ai_secret='chatprovider'");
  Execute(db, "SET ai_model='mock-model'");
}

enum class AiSessionKind : uint8_t {
  Responses,
  Chat,
  CustomSecret,
};

class AiSessionFixture {
public:
  explicit AiSessionFixture(const std::string& case_name,
                            AiSessionKind kind = AiSessionKind::Responses)
      : fixture(case_name) {
    server.Start();
    switch (kind) {
      case AiSessionKind::Chat:
        SetupAiChatSession(fixture, server);
        break;
      case AiSessionKind::CustomSecret:
        Execute(Db(), "SET debug_verify_column_bindings=true");
        Execute(Db(), "SET ai_model='mock-model'");
        break;
      case AiSessionKind::Responses:
        SetupAiSession(fixture, server);
        break;
    }
  }

  [[nodiscard]] const MockAiServer& Server() const {
    return server;
  }

  duckdb::Connection& Db() {
    return fixture.Db();
  }

  [[nodiscard]] duckdb::Connection PeerConnection() const {
    return fixture.PeerConnection();
  }

private:
  MockAiServer server;
  PlanFixture fixture;
};

inline bool ScalarBool(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireNoError(*result, "query failed: " + sql);
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->ColumnCount() == 1));
  const auto value = result->Collection().GetValue(0, 0);
  REQUIRE((value.type().id() == duckdb::LogicalTypeId::BOOLEAN));
  return value.GetValue<bool>();
}

inline std::vector<std::string> RecordedRequests(const MockAiServer& server,
                                                 const std::string& fragment) {
  return server.Requests(fragment);
}

inline int64_t RecordedRequestCount(const MockAiServer& server, const std::string& fragment) {
  return server.RequestCount(fragment);
}

inline void RequireAllRequestsContain(const MockAiServer& server, const std::string& fragment,
                                      const std::string& fragment_text) {
  const auto bodies = RecordedRequests(server, fragment);
  INFO("requests carrying " << fragment << ": " << bodies.size());
  REQUIRE(!bodies.empty());
  for (const auto& body : bodies) {
    INFO("request body: " << body);
    REQUIRE((body.find(fragment_text) != std::string::npos));
  }
}

}
