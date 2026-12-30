#include "ai_assertions.hpp"

#include "duckdb/hyleon/functions/ai/ai_internal.hpp"
#include "duckdb/hyleon/functions/ai/ai_provider_gate.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace ::hyleon::common::json;
using namespace ::hyleon::testing;

namespace {

std::string ExplainValue(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireNoError(*result, "explain failed: " + sql);
  REQUIRE((result->ColumnCount() == 2));
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->ColumnName(1).GetIdentifierName() == "explain_value"));
  return result->Collection().GetValue(1, 0).GetValue<std::string>();
}

TEST_CASE("the AI scalar functions substitute template arguments in one pass", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval('tag {0}', 'robot')", {"mock:mock-model:tag robot"});
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('static prompt', 'unused')", "belong to it");
  RequireRows(db, "SELECT ai_eval('static prompt')", {"mock:mock-model:static prompt"});
  RequireRows(db, "SELECT ai_eval('tag {0} {2}', 'cup', 'unused', 'robot')",
              {"mock:mock-model:tag cup robot"});

  RequireRows(db,
              "SELECT ai_eval('tag {0}', label) FROM (VALUES ('duck'), ('robot')) AS t(label) "
              "ORDER BY label",
              {"mock:mock-model:tag duck", "mock:mock-model:tag robot"});

  RequireRows(db, "SELECT ai_eval('{0} {1}', '{1}', 'x')", {"mock:mock-model:{1} x"});

  RequireRows(db, "SELECT ai_eval('tag {0}', NULL::VARCHAR)", {"NULL"});
}

TEST_CASE("an AI output reads the input columns the resolver bound to it", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_binding");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT a, ai_eval('{0} {1}', b, a) FROM (VALUES ('x', 'y')) AS t(a, b)",
              {"x|mock:mock-model:y x"});
}

TEST_CASE("ai_eval_json returns the structured field the mock fills", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_json");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval_json(" + AiTagSchema() + ", 'tag {0}', 'robot')",
              {R"({"tag":"tag robot"})"});
  RequireRows(db, "SELECT ai_eval_json(" + AiTagSchema() + ", 'static json prompt')",
              {R"({"tag":"static json prompt"})"});
}

TEST_CASE("ai_pred answers as a predicate and filters rows", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_pred");
  auto& db = fixture.Db();

  REQUIRE(ScalarBool(db, "SELECT ai_pred('is this robot-related? {0}', 'robot')"));
  REQUIRE(!ScalarBool(db, "SELECT ai_pred('is this robot-related? {0}', 'duck')"));
  RequireRows(db,
              "SELECT label FROM (VALUES ('duck'), ('robot')) AS t(label) "
              "WHERE ai_pred('is this robot-related? {0}', label) ORDER BY label",
              {"robot"});
  REQUIRE(ScalarBool(
      db, "SELECT ai_pred('is this robot-related? {2}', 'unused0', 'unused1', 'robot')"));
}

TEST_CASE("escaped non-ASCII in a response decodes to the characters it names", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_unicode");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT length(x), x FROM (SELECT ai_eval('MOCK_UNICODE café ΩΩ') || '' AS x)",
              {"36|mock:mock-model:MOCK_UNICODE café ΩΩ"});
}

TEST_CASE("an empty chunk sends no request", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_empty");
  auto& db = fixture.Db();

  RequireRows(
      db,
      "SELECT ai_eval('EMPTYROW tag {0}', 'robot') AS value FROM (VALUES (1), (2)) AS t(id) "
      "WHERE id = 0",
      {});
  REQUIRE((RecordedRequestCount(fixture.Server(), "EMPTYROW") == 0));
}

TEST_CASE("the optimizer places an AI call in AIProjection and AIFilter", "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_plan");
  auto& db = fixture.Db();

  const auto projection = ExplainValue(
      db, "EXPLAIN SELECT ai_eval('tag {0}', label) FROM (VALUES ('robot')) AS t(label)");
  INFO("plan:\n" << projection);
  REQUIRE((projection.find("AIProjection") != std::string::npos));

  const auto filter = ExplainValue(db,
                                   "EXPLAIN SELECT label FROM (VALUES ('duck'), ('robot')) "
                                   "AS t(label) WHERE ai_pred('is this robot-related? {0}', "
                                   "label)");
  INFO("plan:\n" << filter);
  REQUIRE((filter.find("AIFilter") != std::string::npos));

  const auto named = ExplainValue(
      db, "EXPLAIN SELECT label, ai_eval('tag {0}', label) FROM (VALUES ('a')) AS t(label)");
  INFO("plan:\n" << named);
  REQUIRE((named.find("ai_calls=ai_eval") != std::string::npos));
  REQUIRE((named.find("prompt_column=label") != std::string::npos));
  REQUIRE((named.find("ai_model=mock-model") != std::string::npos));
}

TEST_CASE("a template that references an argument the call does not pass is rejected",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_missing_argument");
  auto& db = fixture.Db();

  ExecuteExpectErrorContaining(db, "SELECT ai_eval('describe {}', 'x')", "unsupported placeholder");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('describe {topic}', 'x')",
                               "unsupported placeholder");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('tag {0}')",
                               "prompt template references argument {0}, got 0 arguments");
  ExecuteExpectErrorContaining(db, "SELECT ai_pred('tag {0}')",
                               "prompt template references argument {0}, got 0 arguments");
}

TEST_CASE("a placeholder argument index that overflows is rejected before any request",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_basic_functions_overflowing_argument_index");
  auto& db = fixture.Db();

  for (const auto& template_text :
       {"OVERFLOW_IDX tag {18446744073709551616}", "OVERFLOW_IDX tag {18446744073709551615}",
        "OVERFLOW_IDX tag {99999999999999999999}"}) {
    INFO("template: " << template_text);
    ExecuteExpectErrorContaining(
        db, "SELECT ai_eval(" + SqlLiteral(template_text) + ", 'row')",
        "prompt template has a placeholder at offset 17 whose argument index is too large");
    ExecuteExpectErrorContaining(
        db, "SELECT ai_pred(" + SqlLiteral(template_text) + ", 'row')",
        "prompt template has a placeholder at offset 17 whose argument index is too large");
    ExecuteExpectErrorContaining(
        db, "SELECT ai_eval_json(" + AiTagSchema() + ", " + SqlLiteral(template_text) + ", 'row')",
        "prompt template has a placeholder at offset 17 whose argument index is too large");
  }
  REQUIRE((RecordedRequestCount(fixture.Server(), "OVERFLOW_IDX") == 0));

  RequireRows(db, "SELECT ai_eval('overflow idx {0}', 'row')",
              {"mock:mock-model:overflow idx row"});
  REQUIRE((RecordedRequestCount(fixture.Server(), "overflow idx") == 1));
}

TEST_CASE("a single row goes through the batch request contract", "[ai_assertions]") {
  AiSessionFixture fixture("ai_batch_requests_single");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval('BATCHREQ_SINGLE same {0}', 'row')",
              {"mock:mock-model:BATCHREQ_SINGLE same row"});
  REQUIRE((RecordedRequestCount(fixture.Server(), "BATCHREQ_SINGLE") == 1));
  RequireAllRequestsContain(fixture.Server(), "BATCHREQ_SINGLE", "\"items\"");
}

TEST_CASE("one chunk is one request whatever the row count", "[ai_assertions]") {
  AiSessionFixture fixture("ai_batch_requests_chunk");
  auto& db = fixture.Db();

  RequireRows(db,
              "SELECT ai_eval('BATCHREQ_CHUNK count {0}', label) FROM (VALUES ('a'), ('b'), ('c')) "
              "AS t(label) ORDER BY label",
              {"mock:mock-model:BATCHREQ_CHUNK count a", "mock:mock-model:BATCHREQ_CHUNK count b",
               "mock:mock-model:BATCHREQ_CHUNK count c"});
  REQUIRE((RecordedRequestCount(fixture.Server(), "BATCHREQ_CHUNK") == 1));

  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM (SELECT label FROM (VALUES ('robot'), ('robot'), "
                       "('robot')) AS t(label) WHERE ai_pred('BATCHREQ_PRED is this "
                       "robot-related? {0}', label)) AS answered") == 3));
  REQUIRE((RecordedRequestCount(fixture.Server(), "BATCHREQ_PRED") == 1));
}

TEST_CASE("the image functions pass one image or a list of images to the model",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_image_functions");
  auto& db = fixture.Db();
  Execute(db, "SET ai_max_images_per_call=2");

  RequireRows(db,
              "WITH images AS (SELECT " + AiTinyPngSql() +
                  " AS image) SELECT ai_eval_with_img('tag image {0}', 'robot', image) "
                  "FROM images",
              {"image:1:mock:mock-model:tag image robot"});

  RequireRows(db,
              "WITH images AS (SELECT [" + AiTinyPngSql() + ", " + AiTinyPngSql() +
                  "] AS images) SELECT ai_eval_with_img('tag image list', images) FROM images",
              {"image:2:mock:mock-model:tag image list"});

  RequireRows(db,
              "WITH images AS (SELECT " + AiTinyPngSql() +
                  " AS image) SELECT ai_eval_json_with_img(" + AiTagSchema() +
                  ", 'tag image json {0}', 'robot', image) FROM images",
              {R"({"tag":"image:1:tag image json robot"})"});

  REQUIRE(ScalarBool(db, "WITH images AS (SELECT " + AiTinyPngSql() +
                             " AS image) SELECT ai_pred_with_img('is this robot-related? {0}', "
                             "'robot', image) FROM images"));
}

TEST_CASE("an image call over the image limit is rejected before the request", "[ai_assertions]") {
  AiSessionFixture fixture("ai_image_functions_limit");
  auto& db = fixture.Db();

  Execute(db, "SET ai_max_images_per_call=1");
  ExecuteExpectErrorContaining(db,
                               "WITH images AS (SELECT [" + AiTinyPngSql() + ", " + AiTinyPngSql() +
                                   "] AS images) SELECT ai_eval_with_img('tag image list', images) "
                                   "FROM images",
                               "image argument contains 2 images, but at most 1 are allowed");
}

TEST_CASE("the image functions validate their arguments", "[ai_assertions]") {
  AiSessionFixture fixture("ai_image_functions_arguments");
  auto& db = fixture.Db();

  ExecuteExpectErrorContaining(
      db, "SELECT ai_eval_with_img('tag image')",
      "ai_eval_with_img expects prompt_template followed by an image BLOB or BLOB[]");
  ExecuteExpectErrorContaining(
      db,
      "WITH bad AS (SELECT from_base64('aGVsbG8=') AS image) SELECT ai_eval_with_img('tag "
      "image', image) FROM bad",
      "image argument must be a JPEG, PNG, or WebP BLOB; got unknown binary");
}

TEST_CASE("a provider batch answer is reattached by the index it echoes", "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_batch");
  auto& db = fixture.Db();

  RequireRows(db,
              "SELECT ai_eval('batch {0}', label) FROM (VALUES ('one'), ('two')) AS t(label) "
              "ORDER BY label",
              {"mock:mock-model:batch one", "mock:mock-model:batch two"});

  RequireRows(db,
              "SELECT ai_eval_json(" + AiTagSchema() +
                  ", 'batch json {0}', label) FROM (VALUES ('one'), ('two')) AS t(label) "
                  "ORDER BY label",
              {R"({"tag":"batch json one"})", R"({"tag":"batch json two"})"});
}

TEST_CASE("the secret's default model answers when no model is set", "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_default_model");
  auto& db = fixture.Db();

  Execute(db, "CREATE OR REPLACE SECRET openai (TYPE ai_provider, api_type 'openai', base_url " +
                  SqlLiteral(AiBaseUrl(fixture.Server())) +
                  ", api_key 'test-key', default_model 'secret-model')");
  Execute(db, "SET ai_model=''");
  RequireRows(db, "SELECT ai_eval('tag {0}', 'seal')", {"mock:secret-model:tag seal"});
}

TEST_CASE("a provider secret without api_type and an unimplemented api_type are rejected",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_secret_errors");
  auto& db = fixture.Db();

  ExecuteExpectErrorContaining(db,
                               "CREATE OR REPLACE SECRET invalid (TYPE ai_provider, base_url " +
                                   SqlLiteral(AiBaseUrl(fixture.Server())) + ")",
                               "ai_provider secret requires api_type");
  Execute(db,
          "CREATE OR REPLACE SECRET unsupported (TYPE ai_provider, api_type 'anthropic', "
          "base_url " +
              SqlLiteral(AiBaseUrl(fixture.Server())) + ")");
  Execute(db, "SET ai_secret='unsupported'");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('prompt')",
                               "ai_provider api_type 'anthropic' is not implemented");
}

TEST_CASE("control characters in a prompt are escaped in the request body", "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_control_characters");
  auto& db = fixture.Db();

  Execute(db, "SELECT ai_eval('MOCK_CONTROL a' || chr(1) || 'b') || ''");
  const auto bodies = RecordedRequests(fixture.Server(), "MOCK_CONTROL");
  REQUIRE((bodies.size() == 1));
  auto result = db.Query("SELECT CAST(json_valid(" + SqlLiteral(bodies.front()) + ") AS INTEGER)");
  RequireNoError(*result, "json_valid on the recorded request failed");
  REQUIRE((result->Collection().GetValue(0, 0).GetValue<int32_t>() == 1));

  const std::string raw =
      std::string("quote\" slash\\ ") + '\b' + '\f' + '\n' + '\r' + '\t' + static_cast<char>(0x01);
  const std::string escaped = R"(quote\" slash\\ \b\f\n\r\t\u0001)";
  REQUIRE((::hyleon::common::json::JsonEscape(raw) == escaped));
  REQUIRE((::hyleon::common::json::JsonQuote(raw) == "\"" + escaped + "\""));
  REQUIRE((::hyleon::common::json::JsonEscape("caf\xc3\xa9") == "caf\xc3\xa9"));
}

TEST_CASE("a batch answer index outside the inputs is reported with its own value",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_negative_index");
  auto& db = fixture.Db();
  // The mock streams back the JSON between MOCK_RESULT_JSON: and MOCK_END when the prompt
  // names it; the request carries it JSON-escaped and the mock unescapes it.
  const std::string answer =
      R"SQL(MOCK_RESULT_JSON:{"results":[{"index":-1,"result":"alpha"},)SQL"
      R"SQL({"index":1,"result":"beta"}]}MOCK_END Evaluate the following predicate. {0})SQL";

  ExecuteExpectErrorContaining(db,
                               "SELECT ai_eval(" + SqlLiteral(answer) +
                                   ", label) FROM (VALUES ('x'), ('y')) AS t(label) ORDER BY label",
                               "-1 is out of range for 2 inputs");

  const std::string beyond =
      R"SQL(MOCK_RESULT_JSON:{"results":[{"index":2,"result":"alpha"},)SQL"
      R"SQL({"index":1,"result":"beta"}]}MOCK_END Evaluate the following predicate. {0})SQL";
  ExecuteExpectErrorContaining(db,
                               "SELECT ai_eval(" + SqlLiteral(beyond) +
                                   ", label) FROM (VALUES ('x'), ('y')) AS t(label) ORDER BY label",
                               "2 is out of range for 2 inputs");
}

TEST_CASE("a reversed batch answer keeps every answer on its own row", "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_reverse");
  auto& db = fixture.Db();

  RequireRows(db,
              "SELECT ai_eval('MOCK_REVERSE tag {0}', label) FROM (VALUES ('a'), ('b'), ('c')) "
              "AS t(label) ORDER BY label",
              {"mock:mock-model:MOCK_REVERSE tag a", "mock:mock-model:MOCK_REVERSE tag b",
               "mock:mock-model:MOCK_REVERSE tag c"});
}

TEST_CASE("ai_request_options are merged into the request body and override it",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_request_options_merge");
  auto& db = fixture.Db();

  Execute(db,
          "SET ai_request_options='{\"model\":\"option-model\",\"temperature\":0,"
          "\"max_tokens\":2048,\"thinking\":{\"type\":\"disabled\"}}'");
  RequireRows(db, "SELECT ai_eval('OPTIONSMERGED tag {0}', 'robot')",
              {"mock:option-model:OPTIONSMERGED tag robot"});

  const auto bodies = RecordedRequests(fixture.Server(), "OPTIONSMERGED");
  REQUIRE((bodies.size() == 1));
  INFO("request body: " << bodies.front());
  REQUIRE((bodies.front().find("\"temperature\":0") != std::string::npos));
  REQUIRE((bodies.front().find("\"max_tokens\":2048") != std::string::npos));
  REQUIRE((bodies.front().find("\"thinking\":{\"type\":\"disabled\"}") != std::string::npos));
  auto validity =
      db.Query("SELECT CAST(json_valid(" + SqlLiteral(bodies.front()) + ") AS INTEGER)");
  RequireNoError(*validity, "json_valid on the merged request failed");
  REQUIRE((validity->Collection().GetValue(0, 0).GetValue<int32_t>() == 1));
}

TEST_CASE("a secret's request_options apply unless the setting names them", "[ai_assertions]") {
  AiSessionFixture fixture("ai_request_options_secret");
  auto& db = fixture.Db();

  Execute(db,
          "CREATE OR REPLACE SECRET optionsprovider (TYPE ai_provider, api_type 'openai', "
          "base_url " +
              SqlLiteral(AiBaseUrl(fixture.Server())) +
              ", api_key 'test-key', request_options '{\"temperature\":1}')");
  Execute(db, "SET ai_secret='optionsprovider'");
  RequireRows(db, "SELECT ai_eval('OPTIONSSECRET first')", {"mock:mock-model:OPTIONSSECRET first"});
  auto bodies = RecordedRequests(fixture.Server(), "OPTIONSSECRET");
  REQUIRE((bodies.size() == 1));
  REQUIRE((bodies.front().find("\"temperature\":1") != std::string::npos));

  Execute(db, "SET ai_request_options='{\"temperature\":2}'");
  RequireRows(db, "SELECT ai_eval('OPTIONSSECRET second')",
              {"mock:mock-model:OPTIONSSECRET second"});
  bodies = RecordedRequests(fixture.Server(), "OPTIONSSECRET");
  REQUIRE((bodies.size() == 2));
  REQUIRE((bodies.back().find("\"temperature\":2") != std::string::npos));
  REQUIRE((bodies.back().find("\"temperature\":1") == std::string::npos));
}

TEST_CASE("a truncated provider answer is a syntax error, not a missing field", "[ai_assertions]") {
  AiSessionFixture fixture("ai_invalid_json_syntax");
  auto& db = fixture.Db();

  const auto eval_json =
      ExecuteExpectError(db, "SELECT ai_eval_json(" + AiTagSchema() + ", 'MOCK_TRUNCATED json')");
  INFO("ai_eval_json error: " << eval_json);
  REQUIRE((eval_json.find("is not valid JSON") != std::string::npos));
  REQUIRE((eval_json.find("at byte") != std::string::npos));
  REQUIRE((eval_json.find("results") == std::string::npos));

  const auto eval_text = ExecuteExpectError(db, "SELECT ai_eval('MOCK_TRUNCATED text')");
  INFO("ai_eval error: " << eval_text);
  REQUIRE((eval_text.find("is not valid JSON") != std::string::npos));
  REQUIRE((eval_text.find("at byte") != std::string::npos));
  REQUIRE((eval_text.find("results") == std::string::npos));

  const auto pred = ExecuteExpectError(db, "SELECT ai_pred('MOCK_TRUNCATED pred')");
  INFO("ai_pred error: " << pred);
  REQUIRE((pred.find("is not valid JSON") != std::string::npos));
  REQUIRE((pred.find("at byte") != std::string::npos));
  REQUIRE((pred.find("field 'answer'") == std::string::npos));
}

TEST_CASE("a provider answer that is not JSON at all names the syntax error", "[ai_assertions]") {
  AiSessionFixture fixture("ai_invalid_json_not_json");
  auto& db = fixture.Db();

  const auto error = ExecuteExpectError(db, "SELECT ai_eval('MOCK_NOT_JSON text')");
  INFO("error: " << error);
  REQUIRE((error.find("an event payload is not valid JSON") != std::string::npos));
  REQUIRE((error.find("at byte") != std::string::npos));
  REQUIRE((error.find("does not contain completed output text") != std::string::npos));
}

TEST_CASE("a truncated chat completions answer is a syntax error", "[ai_assertions]") {
  AiSessionFixture fixture("ai_invalid_json_chat", AiSessionKind::Chat);
  auto& db = fixture.Db();

  const auto error = ExecuteExpectError(db, "SELECT ai_eval('MOCK_TRUNCATED chat')");
  INFO("error: " << error);
  REQUIRE((error.find("OpenAI chat completions response is not valid JSON") != std::string::npos));
  REQUIRE((error.find("at byte") != std::string::npos));
  REQUIRE((error.find("choices[0].message.content") == std::string::npos));
}

TEST_CASE("request options that are not a JSON object name the text they refused",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_request_options_errors");
  auto& db = fixture.Db();

  Execute(db, "SET ai_request_options='[1,2]'");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('OPTIONSERROR prompt')",
                               "ai_request_options must be a JSON object; got: [1,2]");
  Execute(db, "SET ai_request_options='not json'");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('OPTIONSERROR prompt')",
                               "ai_request_options is not valid JSON");
  REQUIRE((RecordedRequestCount(fixture.Server(), "OPTIONSERROR") == 0));
}

TEST_CASE("request options separate a syntax error from a wrong shape", "[ai_assertions]") {
  AiSessionFixture fixture("ai_request_options_shapes");
  auto& db = fixture.Db();

  Execute(db, "SET ai_request_options='{\"a\":'");
  const auto truncated = ExecuteExpectError(db, "SELECT ai_eval('OPTIONSHAPE prompt')");
  INFO("truncated options: " << truncated);
  REQUIRE((truncated.find("ai_request_options is not valid JSON") != std::string::npos));
  REQUIRE((truncated.find("at byte") != std::string::npos));
  REQUIRE((truncated.find("must be a JSON object") == std::string::npos));

  Execute(db, "SET ai_request_options='[]'");
  const auto array = ExecuteExpectError(db, "SELECT ai_eval('OPTIONSHAPE prompt')");
  INFO("array options: " << array);
  REQUIRE((array.find("ai_request_options must be a JSON object; got: []") != std::string::npos));
  REQUIRE((array.find("not valid JSON") == std::string::npos));

  REQUIRE((truncated != array));
  REQUIRE((RecordedRequestCount(fixture.Server(), "OPTIONSHAPE") == 0));
}

TEST_CASE("all six AI functions work over chat/completions", "[ai_assertions]") {
  AiSessionFixture fixture("ai_chat_completions_functions", AiSessionKind::Chat);
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval('CHAT6 tag {0}', 'a')", {"mock:mock-model:CHAT6 tag a"});
  RequireAllRequestsContain(fixture.Server(), "CHAT6 tag", R"("messages":[{"role":"user")");
  RequireAllRequestsContain(fixture.Server(), "CHAT6 tag", R"("type":"text")");
  const auto text_bodies = RecordedRequests(fixture.Server(), "CHAT6 tag");
  INFO("request body: " << text_bodies.front());
  REQUIRE((text_bodies.front().find("\\\"items\\\"") != std::string::npos));

  RequireRows(db, "SELECT ai_eval_json(" + AiTagSchema() + ", 'CHAT6 json {0}', 'a')",
              {R"({"tag":"CHAT6 json a"})"});
  const auto json_bodies = RecordedRequests(fixture.Server(), "CHAT6 json");
  REQUIRE((json_bodies.size() == 1));
  REQUIRE((json_bodies.front().find("\"response_format\":{\"type\":\"json_object\"}") !=
           std::string::npos));

  REQUIRE(ScalarBool(db, "SELECT ai_pred('CHAT6 is this robot-related? {0}', 'robot')"));
  REQUIRE(!ScalarBool(db, "SELECT ai_pred('CHAT6 is this robot-related? {0}', 'duck')"));

  RequireRows(db,
              "WITH images AS (SELECT " + AiTinyPngSql() +
                  " AS image) SELECT ai_eval_with_img('CHAT6 img {0}', 'a', image) FROM images",
              {"image:1:mock:mock-model:CHAT6 img a"});
  RequireRows(db,
              "WITH images AS (SELECT " + AiTinyPngSql() +
                  " AS image) SELECT ai_eval_json_with_img(" + AiTagSchema() +
                  ", 'CHAT6 img json {0}', 'a', image) FROM images",
              {R"({"tag":"image:1:CHAT6 img json a"})"});
  REQUIRE(ScalarBool(db, "WITH images AS (SELECT " + AiTinyPngSql() +
                             " AS image) SELECT ai_pred_with_img('CHAT6 is this robot-related? "
                             "{0}', 'robot', image) FROM images"));
  RequireAllRequestsContain(fixture.Server(), "CHAT6 img", R"("type":"image_url")");

  RequireRows(db,
              "SELECT ai_eval('CHAT6 batch {0}', label) FROM (VALUES ('a'), ('b')) AS t(label) "
              "ORDER BY label",
              {"mock:mock-model:CHAT6 batch a", "mock:mock-model:CHAT6 batch b"});
  RequireRows(db,
              "SELECT ai_eval_json(" + AiTagSchema() +
                  ", 'CHAT6 batch json {0}', label) FROM (VALUES ('a'), ('b')) AS t(label) "
                  "ORDER BY label",
              {R"({"tag":"CHAT6 batch json a"})", R"({"tag":"CHAT6 batch json b"})"});
  REQUIRE((ScalarCount(db,
                       "SELECT count(*) FROM (SELECT label FROM (VALUES ('robot'), ('robot')) AS "
                       "t(label) WHERE ai_pred('CHAT6 batch pred is this robot-related? {0}', "
                       "label)) AS answered") == 2));

  Execute(db, "SET ai_request_options='{\"temperature\":0}'");
  RequireRows(db, "SELECT ai_eval('CHAT6 options {0}', 'row')",
              {"mock:mock-model:CHAT6 options row"});
  REQUIRE((RecordedRequests(fixture.Server(), "CHAT6 options").front().find("\"temperature\":0") !=
           std::string::npos));
}

TEST_CASE("every chat api_type alias and endpoint form reaches chat/completions",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_chat_completions_aliases", AiSessionKind::CustomSecret);
  auto& db = fixture.Db();

  for (const auto* api_type : {"chat", "openai_chat", "chat_completions"}) {
    const std::string type(api_type);
    Execute(db, "CREATE OR REPLACE SECRET aliasprovider (TYPE ai_provider, api_type '" + type +
                    "', base_url " + SqlLiteral(AiBaseUrl(fixture.Server())) +
                    ", api_key 'test-key')");
    Execute(db, "SET ai_secret='aliasprovider'");
    RequireRows(db, "SELECT ai_eval('CHATALIAS " + type + "')",
                {"mock:mock-model:CHATALIAS " + type});
  }

  Execute(db,
          "CREATE OR REPLACE SECRET suffixprovider (TYPE ai_provider, api_type 'chat', "
          "base_url " +
              SqlLiteral(AiBaseUrl(fixture.Server()) + "/chat/completions") +
              ", api_key 'test-key')");
  Execute(db, "SET ai_secret='suffixprovider'");
  RequireRows(db, "SELECT ai_eval('CHATALIAS suffix')", {"mock:mock-model:CHATALIAS suffix"});

  Execute(db,
          "CREATE OR REPLACE SECRET pathprovider (TYPE ai_provider, api_type 'chat', "
          "base_url " +
              SqlLiteral(AiBaseUrl(fixture.Server())) +
              ", api_key 'test-key', chat_path '/chat/completions')");
  Execute(db, "SET ai_secret='pathprovider'");
  RequireRows(db, "SELECT ai_eval('CHATALIAS path')", {"mock:mock-model:CHATALIAS path"});

  Execute(db,
          "CREATE OR REPLACE SECRET badpathprovider (TYPE ai_provider, api_type 'chat', "
          "base_url " +
              SqlLiteral(AiBaseUrl(fixture.Server())) +
              ", api_key 'test-key', chat_path 'chat/completions')");
  Execute(db, "SET ai_secret='badpathprovider'");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('CHATALIAS badpath')",
                               "chat_path 'chat/completions' must start with '/'");
}

TEST_CASE("a provider error status is reported with a bounded body preview", "[ai_assertions]") {
  AiSessionFixture fixture("ai_provider_error_status", AiSessionKind::CustomSecret);
  auto& db = fixture.Db();

  for (const auto* api_type : {"chat", "openai"}) {
    const std::string type(api_type);
    Execute(db, "CREATE OR REPLACE SECRET errorprovider (TYPE ai_provider, api_type '" + type +
                    "', base_url " + SqlLiteral(AiBaseUrl(fixture.Server())) +
                    ", api_key 'test-key')");
    Execute(db, "SET ai_secret='errorprovider'");
    ExecuteExpectErrorContaining(db, "SELECT ai_eval('MOCK_HTTP_500 " + type + "')",
                                 "AI provider returned HTTP 500");
    const auto error = ExecuteExpectError(db, "SELECT ai_eval('MOCK_HTTP_500 " + type + "')");
    INFO("error: " << error);
    REQUIRE((error.find("mock provider exploded") != std::string::npos));
    REQUIRE((error.find("...") != std::string::npos));
    REQUIRE((error.size() < 1000));
  }

  Execute(db, "CREATE OR REPLACE SECRET emptychat (TYPE ai_provider, api_type 'chat', base_url " +
                  SqlLiteral(AiBaseUrl(fixture.Server())) + ", api_key 'test-key')");
  Execute(db, "SET ai_secret='emptychat'");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('MOCK_NO_CHOICES chat')",
                               "has no choices[0].message.content");
}

TEST_CASE("a system option becomes a system message on both transports", "[ai_assertions]") {
  AiSessionFixture fixture("ai_system_prompt", AiSessionKind::CustomSecret);
  auto& db = fixture.Db();
  Execute(db, "CREATE SECRET chatprovider (TYPE ai_provider, api_type 'chat', base_url " +
                  SqlLiteral(AiBaseUrl(fixture.Server())) + ", api_key 'test-key')");
  Execute(db, "CREATE SECRET respprovider (TYPE ai_provider, api_type 'openai', base_url " +
                  SqlLiteral(AiBaseUrl(fixture.Server())) + ", api_key 'test-key')");

  Execute(db, "SET ai_secret='respprovider'");
  RequireRows(db, "SELECT ai_eval('SYSRESP tag {0}', 'a', {'system': 'You are strict.'})",
              {"mock:mock-model:SYSRESP tag a"});
  const auto responses = RecordedRequests(fixture.Server(), "SYSRESP");
  REQUIRE((responses.size() == 1));
  INFO("request body: " << responses.front());
  REQUIRE((responses.front().find("\"input\":[{\"role\":\"system\",\"content\":[{\"type\":"
                                  "\"input_text\",\"text\":\"You are strict.\"}]},{\"role\":") !=
           std::string::npos));

  Execute(db, "SET ai_secret='chatprovider'");
  RequireRows(db, "SELECT ai_eval('SYSCHAT tag {0}', 'a', {'system': 'You are strict.'})",
              {"mock:mock-model:SYSCHAT tag a"});
  const auto chat = RecordedRequests(fixture.Server(), "SYSCHAT");
  REQUIRE((chat.size() == 1));
  INFO("request body: " << chat.front());
  REQUIRE((chat.front().find("\"messages\":[{\"role\":\"system\",\"content\":\"You are strict.\"},"
                             "{\"role\":\"user\"") != std::string::npos));

  RequireRows(
      db,
      "SELECT ai_eval_json(" + AiTagSchema() + ", 'SYSJSON {0}', 'a', {'system': 'Be strict.'})",
      {R"({"tag":"SYSJSON a"})"});
  const auto json = RecordedRequests(fixture.Server(), "SYSJSON");
  REQUIRE((json.size() == 1));
  REQUIRE((json.front().find("Be strict.") != std::string::npos));
}

TEST_CASE("a call without options sends the body it always sent", "[ai_assertions]") {
  AiSessionFixture fixture("ai_system_prompt_default");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval('SYSOLD tag {0}', 'a')", {"mock:mock-model:SYSOLD tag a"});
  RequireRows(db, "SELECT ai_eval('SYSOLD tag {0}', 'a', {'system': ''})",
              {"mock:mock-model:SYSOLD tag a"});
  const auto bodies = RecordedRequests(fixture.Server(), "SYSOLD");
  REQUIRE((bodies.size() == 2));
  INFO("request body: " << bodies.front());
  REQUIRE((bodies.front().find("\"role\":\"system\"") == std::string::npos));
  REQUIRE((bodies.front() == bodies.back()));
}

TEST_CASE("an options struct with an unknown key is refused naming the key", "[ai_assertions]") {
  AiSessionFixture fixture("ai_system_prompt_unknown_key");
  auto& db = fixture.Db();

  ExecuteExpectErrorContaining(
      db, "SELECT ai_eval('options {0}', 'a', {'system': 'x', 'temperature': 1})",
      "unknown AI option 'temperature'");
  ExecuteExpectErrorContaining(db, "SELECT ai_pred('options {0}', 'a', {'temperature': 1})",
                               "unknown AI option 'temperature'");
  REQUIRE((RecordedRequestCount(fixture.Server(), "options ") == 0));
}

TEST_CASE("an image call keeps its images when it names a system option", "[ai_assertions]") {
  AiSessionFixture fixture("ai_system_prompt_with_image");
  auto& db = fixture.Db();

  RequireRows(db,
              "WITH images AS (SELECT " + AiTinyPngSql() +
                  " AS image) SELECT ai_eval_with_img('SYSIMGTAG {0}', 'a', image, "
                  "{'system': 'You are strict.'}) FROM images",
              {"image:1:mock:mock-model:SYSIMGTAG a"});
  const auto bodies = RecordedRequests(fixture.Server(), "SYSIMGTAG");
  REQUIRE((bodies.size() == 1));
  INFO("request body: " << bodies.front());
  REQUIRE((bodies.front().find("input_image") != std::string::npos));
  REQUIRE((bodies.front().find("\"role\":\"system\"") != std::string::npos));
}

TEST_CASE("rows that name different system messages go out one at a time", "[ai_assertions]") {
  AiSessionFixture fixture("ai_system_prompt_per_row");
  auto& db = fixture.Db();

  RequireRows(
      db,
      "SELECT ai_eval('SYSROWS {0}', label, {'system': 'for ' || label}) FROM (VALUES ('a'), "
      "('b')) AS t(label) ORDER BY 1",
      {"mock:mock-model:SYSROWS a", "mock:mock-model:SYSROWS b"});
  REQUIRE((RecordedRequestCount(fixture.Server(), "SYSROWS") == 2));
  std::string joined;
  for (auto& body : RecordedRequests(fixture.Server(), "SYSROWS")) {
    joined += body;
  }
  REQUIRE((joined.find("for a") != std::string::npos));
  REQUIRE((joined.find("for b") != std::string::npos));

  RequireRows(db,
              "SELECT ai_eval('SYSSHARED {0}', label, {'system': 'shared'}) FROM (VALUES ('a'), "
              "('b')) AS t(label) ORDER BY 1",
              {"mock:mock-model:SYSSHARED a", "mock:mock-model:SYSSHARED b"});
  REQUIRE((RecordedRequestCount(fixture.Server(), "SYSSHARED") == 1));
  REQUIRE((RecordedRequests(fixture.Server(), "SYSSHARED").front().find("\"role\":\"system\"") !=
           std::string::npos));
}

TEST_CASE("a predicate call can name a system message", "[ai_assertions]") {
  AiSessionFixture fixture("ai_system_prompt_predicate");
  auto& db = fixture.Db();

  REQUIRE(ScalarBool(db,
                     "SELECT ai_pred('SYSPRED is this robot-related? {0}', 'robot', "
                     "{'system': 'You are a strict judge.'})"));
  const auto bodies = RecordedRequests(fixture.Server(), "SYSPRED");
  REQUIRE((bodies.size() == 1));
  INFO("request body: " << bodies.front());
  REQUIRE((bodies.front().find("You are a strict judge.") != std::string::npos));

  REQUIRE(ScalarBool(db, "WITH images AS (SELECT " + AiTinyPngSql() +
                             " AS image) SELECT ai_pred_with_img('SYSPREDIMG is this "
                             "robot-related? {0}', 'robot', image, {'system': 'Strict.'}) FROM "
                             "images"));
  const auto image_bodies = RecordedRequests(fixture.Server(), "SYSPREDIMG");
  REQUIRE((image_bodies.size() == 1));
  REQUIRE((image_bodies.front().find("data:image/") != std::string::npos));
  REQUIRE((image_bodies.front().find("Strict.") != std::string::npos));
}

TEST_CASE("ai_max_concurrency caps the requests in flight to one provider", "[ai_assertions]") {
  AiSessionFixture fixture("ai_max_concurrency", AiSessionKind::Chat);
  auto& db = fixture.Db();
  (void)db;

  constexpr int32_t CONCURRENCY = 2;
  constexpr int32_t CALLS = 8;
  std::vector<std::string> errors(CALLS);
  std::vector<std::thread> callers;
  callers.reserve(CALLS);
  for (int32_t index = 0; index < CALLS; index++) {
    callers.emplace_back([&fixture, &errors, index]() {
      auto connection = fixture.PeerConnection();
      Execute(connection, "SET ai_secret='chatprovider'");
      Execute(connection, "SET ai_model='mock-model'");
      Execute(connection, "SET ai_max_concurrency=" + std::to_string(CONCURRENCY));
      auto result = connection.Query("SELECT ai_eval('CONCURRENCY probe " + std::to_string(index) +
                                     " MOCK_DELAY_MS_100')");
      if (result->HasError()) {
        errors[index] = result->GetError();
      }
    });
  }
  for (auto& caller : callers) {
    caller.join();
  }
  for (auto& error : errors) {
    INFO("caller failed: " << error);
    REQUIRE(error.empty());
  }
  REQUIRE((fixture.Server().RequestCount("CONCURRENCY probe") == CALLS));
  INFO("max in flight: " << fixture.Server().MaxConcurrentRequests());
  REQUIRE((fixture.Server().MaxConcurrentRequests() <= CONCURRENCY));
  REQUIRE((fixture.Server().MaxConcurrentRequests() >= 2));
}

TEST_CASE("a session option above its bound is refused before any provider request",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_session_option_bounds");
  auto& db = fixture.Db();

  const std::vector<std::array<std::string, 2>> bounded = {
      {"ai_max_images_per_call", "1024"}, {"ai_http_timeout_s", "86400"},
      {"ai_max_concurrency", "1024"},     {"ai_retries", "10"},
      {"ai_retry_backoff_ms", "30000"},   {"ai_connect_timeout_s", "86400"},
      {"ai_total_timeout_s", "86400"},
  };
  for (const auto& option : bounded) {
    INFO("option: " << option[0]);
    Execute(db, "SET " + option[0] + "=18446744073709551615");
    ExecuteExpectErrorContaining(
        db,
        "WITH images AS (SELECT " + AiTinyPngSql() +
            " AS image) SELECT ai_eval_with_img('BOUNDIMG tag {0}', 'robot', image) FROM images",
        std::vector<std::string>{option[0], "between", option[1], "18446744073709551615"});
    Execute(db, "RESET " + option[0]);
  }
  REQUIRE((fixture.Server().RequestCount("BOUNDIMG") == 0));
  REQUIRE(fixture.Server().Paths().empty());
}

TEST_CASE("ai_retries retries the failures a retry can fix", "[ai_assertions]") {
  AiSessionFixture fixture("ai_retries");
  auto& db = fixture.Db();

  Execute(db, "SET ai_retries=2");
  Execute(db, "SET ai_retry_backoff_ms=1");
  RequireRows(db, "SELECT ai_eval('RETRY429 MOCK_STATUS_429_2 tag {0}', 'a')",
              {"mock:mock-model:RETRY429 MOCK_STATUS_429_2 tag a"});
  REQUIRE((fixture.Server().RequestCount("RETRY429") == 3));

  ExecuteExpectErrorContaining(db, "SELECT ai_eval('RETRY400 MOCK_STATUS_400_1 tag {0}', 'a')",
                               "AI provider returned HTTP 400");
  REQUIRE((fixture.Server().RequestCount("RETRY400") == 1));

  Execute(db, "SET ai_retries=0");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('RETRYNONE MOCK_STATUS_429_3 tag {0}', 'a')",
                               "AI provider returned HTTP 429");
  REQUIRE((fixture.Server().RequestCount("RETRYNONE") == 1));

  Execute(db, "SET ai_retries=1");
  RequireRows(db, "SELECT ai_eval('RETRY503 MOCK_STATUS_503_1 tag {0}', 'a')",
              {"mock:mock-model:RETRY503 MOCK_STATUS_503_1 tag a"});
  REQUIRE((fixture.Server().RequestCount("RETRY503") == 2));
}

TEST_CASE("a call cancelled while the provider is silent returns InterruptException",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_cancel_in_flight", AiSessionKind::Chat);
  auto& db = fixture.Db();
  (void)db;

  constexpr int64_t SILENT_MS = 3000;
  constexpr int64_t INTERRUPT_AFTER_MS = 200;

  auto caller = fixture.PeerConnection();
  Execute(caller, "SET ai_secret='chatprovider'");
  Execute(caller, "SET ai_model='mock-model'");
  Execute(caller, "SET ai_http_timeout_s=60");
  Execute(caller, "SET ai_total_timeout_s=60");

  std::string error;
  std::chrono::milliseconds elapsed{0};
  std::thread worker([&caller, &error, &elapsed]() {
    const auto started = std::chrono::steady_clock::now();
    auto result = caller.Query("SELECT ai_eval('CANCELHANG MOCK_DELAY_MS_" +
                               std::to_string(SILENT_MS) + "')");
    elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    if (result->HasError()) {
      error = result->GetError();
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(INTERRUPT_AFTER_MS));
  caller.Interrupt();
  worker.join();

  INFO("error: " << error);
  INFO("elapsed ms: " << elapsed.count());
  INFO("provider silent ms: " << SILENT_MS);
  REQUIRE((error.find("Interrupt") != std::string::npos));
}

TEST_CASE("a queued request cancelled behind a full gate returns in bounded time",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_gate_cancel", AiSessionKind::Chat);
  auto& db = fixture.Db();
  (void)db;

  std::string holder_error;
  std::thread holder([&fixture, &holder_error]() {
    auto connection = fixture.PeerConnection();
    Execute(connection, "SET ai_secret='chatprovider'");
    Execute(connection, "SET ai_model='mock-model'");
    Execute(connection, "SET ai_max_concurrency=1");
    auto result = connection.Query("SELECT ai_eval('GATEHOLD MOCK_DELAY_MS_3000')");
    if (result->HasError()) {
      holder_error = result->GetError();
    }
  });

  const auto holder_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
  while (fixture.Server().RequestCount("GATEHOLD") == 0 &&
         std::chrono::steady_clock::now() < holder_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE((fixture.Server().RequestCount("GATEHOLD") == 1));

  auto queued = fixture.PeerConnection();
  Execute(queued, "SET ai_secret='chatprovider'");
  Execute(queued, "SET ai_model='mock-model'");
  Execute(queued, "SET ai_max_concurrency=1");
  const int64_t requests_before = fixture.Server().RequestCount("GATEWAIT");
  REQUIRE((requests_before == 0));

  std::string queued_error;
  std::chrono::milliseconds queued_elapsed{0};
  std::thread waiter([&queued, &queued_error, &queued_elapsed]() {
    const auto started = std::chrono::steady_clock::now();
    auto result = queued.Query("SELECT ai_eval('GATEWAIT MOCK_DELAY_MS_1')");
    queued_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    if (result->HasError()) {
      queued_error = result->GetError();
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  queued.Interrupt();
  waiter.join();
  holder.join();

  INFO("holder error: " << holder_error);
  INFO("queued error: " << queued_error);
  INFO("queued elapsed ms: " << queued_elapsed.count());
  REQUIRE(holder_error.empty());
  REQUIRE((queued_error.find("Interrupt") != std::string::npos));
  REQUIRE((queued_elapsed < std::chrono::milliseconds(3000)));
  REQUIRE((fixture.Server().RequestCount("GATEWAIT") == 0));
  REQUIRE((fixture.Server().RequestCount("GATEHOLD") == 1));
}

TEST_CASE("a queued request behind a full gate stops at ai_total_timeout_s", "[ai_assertions]") {
  AiSessionFixture fixture("ai_gate_timeout", AiSessionKind::Chat);
  auto& db = fixture.Db();
  (void)db;

  constexpr int64_t HOLD_MS = 3000;
  constexpr int64_t WAITER_TIMEOUT_S = 1;

  std::string holder_error;
  std::thread holder([&fixture, &holder_error]() {
    auto connection = fixture.PeerConnection();
    Execute(connection, "SET ai_secret='chatprovider'");
    Execute(connection, "SET ai_model='mock-model'");
    Execute(connection, "SET ai_max_concurrency=1");
    Execute(connection, "SET ai_total_timeout_s=60");
    auto result = connection.Query("SELECT ai_eval('GATEHOLD_TIMEOUT MOCK_DELAY_MS_" +
                                   std::to_string(HOLD_MS) + "')");
    if (result->HasError()) {
      holder_error = result->GetError();
    }
  });

  const auto holder_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
  while (fixture.Server().RequestCount("GATEHOLD_TIMEOUT") == 0 &&
         std::chrono::steady_clock::now() < holder_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE((fixture.Server().RequestCount("GATEHOLD_TIMEOUT") == 1));

  auto waiter = fixture.PeerConnection();
  Execute(waiter, "SET ai_secret='chatprovider'");
  Execute(waiter, "SET ai_model='mock-model'");
  Execute(waiter, "SET ai_max_concurrency=1");
  Execute(waiter, "SET ai_total_timeout_s=" + std::to_string(WAITER_TIMEOUT_S));

  std::string waiter_error;
  std::chrono::milliseconds waiter_elapsed{0};
  std::thread queued([&waiter, &waiter_error, &waiter_elapsed]() {
    const auto started = std::chrono::steady_clock::now();
    auto result = waiter.Query("SELECT ai_eval('GATEWAIT_TIMEOUT MOCK_DELAY_MS_1')");
    waiter_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    if (result->HasError()) {
      waiter_error = result->GetError();
    }
  });
  queued.join();
  holder.join();

  INFO("holder error: " << holder_error);
  INFO("waiter error: " << waiter_error);
  INFO("waiter elapsed ms: " << waiter_elapsed.count());
  INFO("holder ms: " << HOLD_MS);
  REQUIRE(holder_error.empty());
  REQUIRE((waiter_error.find("ai_total_timeout_s=1") != std::string::npos));
  REQUIRE((waiter_elapsed < std::chrono::milliseconds(2000)));
  REQUIRE((fixture.Server().RequestCount("GATEWAIT_TIMEOUT") == 0));
  REQUIRE((fixture.Server().RequestCount("GATEHOLD_TIMEOUT") == 1));
}

TEST_CASE("ai_total_timeout_s bounds the retries and their backoff", "[ai_assertions]") {
  AiSessionFixture fixture("ai_total_timeout", AiSessionKind::Chat);
  auto& db = fixture.Db();

  Execute(db, "SET ai_retries=3");
  Execute(db, "SET ai_retry_backoff_ms=5000");
  Execute(db, "SET ai_total_timeout_s=1");

  const auto started = std::chrono::steady_clock::now();
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('TOTALBUDGET MOCK_STATUS_503_9')",
                               "ai_total_timeout_s=1");
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  INFO("elapsed ms: " << elapsed.count());
  REQUIRE((elapsed < std::chrono::milliseconds(5000)));
  REQUIRE((fixture.Server().RequestCount("TOTALBUDGET") == 1));
}

TEST_CASE("a query resolves the provider config once whatever the row count", "[ai_assertions]") {
  AiSessionFixture fixture("ai_config_resolved_once");
  auto& db = fixture.Db();
  auto& context = *db.context;
  const auto& server = fixture.Server();

  Execute(db, "CREATE TABLE ai_rows AS SELECT range AS i, 'PROMPT' AS p FROM range(64)");

  const auto resolved_by = [&context, &server, &db](const std::string& sql) {
    Execute(db, "SELECT ai_refresh_config()");
    const auto before = duckdb::hyleon::functions::ai::AIConfigResolutionCount(context);
    const auto requests_before = server.RequestCount("ONCE_RESOLVE");
    auto result = db.Query(sql);
    RequireNoError(*result, "query failed: " + sql);
    const auto resolved = duckdb::hyleon::functions::ai::AIConfigResolutionCount(context) - before;
    const auto requests = server.RequestCount("ONCE_RESOLVE") - requests_before;
    INFO("sql: " << sql);
    INFO("resolved: " << resolved << " requests: " << requests);
    REQUIRE((resolved == 1));
    return requests;
  };

  REQUIRE((resolved_by("SELECT ai_eval_json(" + AiTagSchema() +
                       ", 'ONCE_RESOLVE ' || i) AS r "
                       "FROM ai_rows") == 1));
  REQUIRE(
      (resolved_by("SELECT ai_eval_json(" + AiTagSchema() +
                   ", 'ONCE_RESOLVE ' || i, {'system': 'sys ' || i}) AS r FROM ai_rows") == 64));
  REQUIRE((resolved_by("SELECT ai_eval_with_img('ONCE_RESOLVE image ' || i, " + AiTinyPngSql() +
                       ") AS r FROM ai_rows") == 64));
  REQUIRE((resolved_by("SELECT ai_pred_with_img('ONCE_RESOLVE pred ' || i, " + AiTinyPngSql() +
                       ") AS r FROM ai_rows") == 64));

  for (idx_t round = 0; round < 3; round++) {
    const auto before = duckdb::hyleon::functions::ai::AIConfigResolutionCount(context);
    auto result = db.Query("SELECT ai_eval_json(" + AiTagSchema() +
                           ", 'ONCE_RESOLVE repeat ' || i) AS r FROM ai_rows");
    RequireNoError(*result, "repeat query failed");
    REQUIRE((duckdb::hyleon::functions::ai::AIConfigResolutionCount(context) == before));
  }
  Execute(db, "DROP TABLE ai_rows");
}

TEST_CASE("a session option change makes the next query read the new value", "[ai_assertions]") {
  AiSessionFixture fixture("ai_config_invalidation");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval('INVALIDATE base')", {"mock:mock-model:INVALIDATE base"});

  Execute(db, "SET ai_model='second-model'");
  RequireRows(db, "SELECT ai_eval('INVALIDATE model')", {"mock:second-model:INVALIDATE model"});

  Execute(db, "SET ai_secret='unusedmodel'");
  Execute(db,
          "CREATE OR REPLACE SECRET unusedmodel (TYPE ai_provider, api_type 'openai', "
          "base_url " +
              SqlLiteral(AiBaseUrl(fixture.Server())) +
              ", api_key 'test-key', default_model 'model-from-secret')");
  RequireRows(db, "SELECT ai_eval('INVALIDATE secret')", {"mock:second-model:INVALIDATE secret"});
  Execute(db, "SET ai_model=NULL");
  RequireRows(db, "SELECT ai_eval('INVALIDATE secret')",
              {"mock:model-from-secret:INVALIDATE secret"});

  Execute(db, "SET ai_request_options='{\"temperature\":3}'");
  RequireRows(db, "SELECT ai_eval('INVALIDATE options')",
              {"mock:model-from-secret:INVALIDATE options"});
  auto bodies = RecordedRequests(fixture.Server(), "INVALIDATE options");
  REQUIRE((bodies.size() == 1));
  INFO("request body: " << bodies.front());
  REQUIRE((bodies.front().find("\"temperature\":3") != std::string::npos));
  Execute(db, "SET ai_request_options=NULL");

  Execute(db, "SET ai_retries=2");
  Execute(db, "SET ai_retry_backoff_ms=1");
  RequireRows(db, "SELECT ai_eval('INVALIDATE retries MOCK_STATUS_429_1 tag {0}', 'a')",
              {"mock:model-from-secret:INVALIDATE retries MOCK_STATUS_429_1 tag a"});
  REQUIRE((fixture.Server().RequestCount("INVALIDATE retries") == 2));
  Execute(db, "SET ai_retries=0");
  ExecuteExpectErrorContaining(db,
                               "SELECT ai_eval('INVALIDATE retryoff MOCK_STATUS_429_9 tag {0}', "
                               "'a')",
                               "AI provider returned HTTP 429");

  Execute(db, "DROP SECRET unusedmodel");
  Execute(db, "SET ai_model='mock-model'");
  ExecuteExpectErrorContaining(db, "SELECT ai_eval('INVALIDATE dropped')",
                               "AI functions require an ai_provider secret base_url");
}

TEST_CASE("a setting change in one query is visible to the next one on the same session",
          "[ai_assertions]") {
  AiSessionFixture fixture("ai_config_rebind");
  auto& db = fixture.Db();

  RequireRows(db, "SELECT ai_eval('REBIND first')", {"mock:mock-model:REBIND first"});
  Execute(db, "SET ai_model='rebound'");
  RequireRows(db, "SELECT ai_eval('REBIND second')", {"mock:rebound:REBIND second"});
  Execute(db, "SET ai_retries=2");
  Execute(db, "SET ai_retries=0");
  RequireRows(db, "SELECT ai_eval('REBIND third')", {"mock:rebound:REBIND third"});
}

TEST_CASE("concurrent gateway lookups do not serialize behind other providers", "[ai_assertions]") {
  const auto nanoseconds_per_lookup = [](int64_t providers, int64_t threads,
                                         int64_t lookups_per_thread) {
    std::vector<std::string> names;
    for (int64_t index = 0; index < providers; index++) {
      names.push_back("http://127.0.0.1:1/contended-" + std::to_string(index));
      duckdb::hyleon::functions::ai::AIProviderGate::For(names.back());
    }
    std::atomic<int64_t> sink{0};
    const auto started = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    for (int64_t thread = 0; thread < threads; thread++) {
      workers.emplace_back([&names, &sink, lookups_per_thread, thread]() {
        int64_t local = 0;
        for (int64_t lookup = 0; lookup < lookups_per_thread; lookup++) {
          local += static_cast<int64_t>(duckdb::hyleon::functions::ai::AIProviderGate::For(
                                            names[(lookup + thread) % names.size()])
                                            ->Limit());
        }
        sink.fetch_add(local);
      });
    }
    for (auto& worker : workers) {
      worker.join();
    }
    REQUIRE((sink.load() >= 0));
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                started)
               .count() /
           (threads * lookups_per_thread);
  };
  nanoseconds_per_lookup(16, 1, 2000);

  const auto single = nanoseconds_per_lookup(16, 1, 20000);
  const auto parallel = nanoseconds_per_lookup(16, 16, 20000);
  INFO("single-thread ns per lookup: " << single);
  INFO("16-thread ns per lookup: " << parallel);
#ifndef HYLEON_COVERAGE_ENABLED
  REQUIRE((parallel <= single * 2));
#endif
}

TEST_CASE("setting the same provider limit again does not rewrite the gate", "[ai_assertions]") {
  auto gate =
      duckdb::hyleon::functions::ai::AIProviderGate::For("http://127.0.0.1:1/limit-write-provider");
  REQUIRE((gate->Limit() == 0));

  gate->SetLimit(3);
  REQUIRE((gate->Limit() == 3));
  gate->SetLimit(3);
  REQUIRE((gate->Limit() == 3));
  gate->SetLimit(0);
  REQUIRE((gate->Limit() == 0));
}

TEST_CASE("a provider gate stays alive while its fast slot still publishes it", "[ai_assertions]") {
  const auto fast_slot_of = [](const std::string& provider) {
    uint64_t hash = 1469598103934665603ULL;
    for (const char character : provider) {
      hash ^= static_cast<uint64_t>(static_cast<unsigned char>(character));
      hash *= 1099511628211ULL;
    }
    return static_cast<std::size_t>(hash % 256);
  };
  std::vector<std::string> seeded;
  seeded.reserve(64);
  for (std::size_t index = 0; index < 64; index++) {
    seeded.push_back("http://127.0.0.1:1/churn-seed-" + std::to_string(index));
    duckdb::hyleon::functions::ai::AIProviderGate::For(seeded.back());
  }
  const std::string target = seeded.front();
  const auto target_slot = fast_slot_of(target);
  auto original = duckdb::hyleon::functions::ai::AIProviderGate::For(target);
  std::weak_ptr<duckdb::hyleon::functions::ai::AIProviderGate> const published = original;
  original.reset();

  std::size_t churned = 0;
  for (std::size_t index = 0; churned < 4200; index++) {
    const std::string name = "http://127.0.0.1:1/churn-next-" + std::to_string(index);
    if (fast_slot_of(name) == target_slot) {
      continue;
    }
    duckdb::hyleon::functions::ai::AIProviderGate::For(name);
    churned++;
  }

  const auto locked = published.lock();
  REQUIRE((locked != nullptr));
  REQUIRE((duckdb::hyleon::functions::ai::AIProviderGate::For(target).get() == locked.get()));
}

}
