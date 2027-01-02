#include "pg_compat_fixture.hpp"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogCompatFixture;
using ::hyleon::testing::Rewrite;

struct JsonFixture : CatalogCompatFixture {
  std::vector<std::string> Values(const std::string& sql) {
    const auto rewritten = Rewrite(sql);
    auto result = connection.Query(rewritten);
    INFO(rewritten);
    INFO((result->HasError() ? result->GetError() : ""));
    REQUIRE((!result->HasError()));
    std::vector<std::string> values;
    for (size_t row = 0; row < result->RowCount(); row++) {
      const auto value = result->Collection().GetValue(0, row);
      values.push_back(value.IsNull() ? "<SQL NULL>" : value.ToString());
    }
    return values;
  }
};

void RequireUnnestRewrite() {
  const auto rewritten = Rewrite("SELECT value FROM jsonb_array_elements('[3,1,2]'::jsonb)");
  REQUIRE(
      (rewritten.find("unnest(\"__hyleon_internal_helpers\".main.__hyleon_json_array_values(") !=
       std::string::npos));
  REQUIRE((rewritten.find("AS jsonb_array_elements(value)") != std::string::npos));
}

void RequireUnnestValues(JsonFixture& fixture) {
  REQUIRE((fixture.Values("SELECT value::text FROM jsonb_array_elements('[3,1,2]'::jsonb)") ==
           std::vector<std::string>{"3", "1", "2"}));
  REQUIRE(
      (fixture.Values("SELECT part::text FROM jsonb_array_elements('[1,1,null]'::jsonb) AS part") ==
       std::vector<std::string>{"1", "1", "null"}));
  REQUIRE((fixture.Values("SELECT count(*) FROM (VALUES ('[1,1]'::jsonb),('[1,1]'::jsonb)) a(doc) "
                          "CROSS JOIN LATERAL jsonb_array_elements(doc) AS item") ==
           std::vector<std::string>{"4"}));
  REQUIRE((fixture.Values("SELECT count(*) FROM (VALUES (NULL::jsonb),('[]'::jsonb)) a(doc) "
                          "LEFT JOIN LATERAL jsonb_array_elements(doc) AS t(value) ON true") ==
           std::vector<std::string>{"2"}));
}

void RequireExistencePredicates(JsonFixture& fixture) {
  REQUIRE((fixture.Values("SELECT '[null,1,true,\"x\"]'::jsonb ? 'x'") ==
           std::vector<std::string>{"true"}));
  REQUIRE((fixture.Values("SELECT '[null,1,true]'::jsonb ? 'null'") ==
           std::vector<std::string>{"false"}));
  REQUIRE(
      (fixture.Values("SELECT '{\"x\":null}'::jsonb ? 'x'") == std::vector<std::string>{"true"}));
  REQUIRE((fixture.Values("SELECT '{}'::jsonb ? NULL") == std::vector<std::string>{"<SQL NULL>"}));
}

void RequireNonArrayDocumentsRejected(JsonFixture& fixture) {
  for (const char* const document : {"'null'", "'{}'", "'1'", "'\"text\"'"}) {
    auto result = fixture.connection.Query(
        Rewrite("SELECT * FROM jsonb_array_elements(" + std::string(document) + "::jsonb)"));
    REQUIRE((result->HasError()));
  }
}

void RequireArrayEvaluationOnce(JsonFixture& fixture) {
  auto created = fixture.connection.Query("CREATE SEQUENCE json_eval_once START 1");
  REQUIRE((!created->HasError()));
  REQUIRE(
      (fixture.Values(
           "SELECT value::text FROM jsonb_array_elements(to_json([nextval('json_eval_once')]))") ==
       std::vector<std::string>{"1"}));
  REQUIRE((fixture.Values("SELECT currval('json_eval_once')") == std::vector<std::string>{"1"}));
}

}

TEST_CASE("PostgreSQL JSON scalar types and values keep null distinctions",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  const std::vector<std::string> expected = {"object", "array",  "string",    "boolean",
                                             "null",   "number", "<SQL NULL>"};
  REQUIRE((fixture.Values("SELECT jsonb_typeof(v::jsonb) FROM (VALUES "
                          "(0,'{}'),(1,'[]'),(2,'\"x\"'),(3,'true'),(4,'null'),(5,'12'),(6,NULL)) "
                          "t(i,v) ORDER BY i") == expected));
  REQUIRE(
      (fixture.Values("SELECT CAST('null' AS jsonb)::text") == std::vector<std::string>{"null"}));
  REQUIRE((fixture.Values("SELECT CAST('{}' AS pg_catalog.jsonb)::text") ==
           std::vector<std::string>{"{}"}));
}

TEST_CASE("json_build_object accepts arbitrary even argument lists",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  REQUIRE((fixture.Values("SELECT json_build_object('a', 1)::text") ==
           std::vector<std::string>{"{\"a\":1}"}));
  REQUIRE((fixture.Values("SELECT json_build_object('a', 1, 'b', 'x', 'c', NULL, 'd', true, "
                          "'e', [1, 2], 'f', coalesce(NULL, 2.5))::text") ==
           std::vector<std::string>{
               "{\"a\":1,\"b\":\"x\",\"c\":null,\"d\":true,\"e\":[1,2],\"f\":2.5}"}));
  REQUIRE((fixture.Values("SELECT json_build_object(1, 'one')::text") ==
           std::vector<std::string>{"{\"1\":\"one\"}"}));
  REQUIRE((fixture.Values("SELECT json_build_object()::text") == std::vector<std::string>{"{}"}));
  REQUIRE((fixture.Values("SELECT pg_catalog.json_build_object('a', 1)::text") ==
           std::vector<std::string>{"{\"a\":1}"}));
  auto odd = fixture.connection.Query(Rewrite("SELECT json_build_object('a', 1, 'b')"));
  REQUIRE((odd->HasError()));
}

TEST_CASE("PostgreSQL JSON paths use runtime containers and preserve missing versus JSON null",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  const std::vector<std::pair<std::string, std::string>> cases = {
      {R"('{"a":{"b":[1,2]}}'::jsonb #> '{a,b}')", "[1,2]"},
      {"'{\"a\":1}'::jsonb #> '{}'", "{\"a\":1}"},
      {"'[1,2]'::jsonb #> '{-1}'", "2"},
      {"'[1,2]'::jsonb #> '{\" 1\"}'", "2"},
      {"'[1,2]'::jsonb #> '{\"1 \"}'", "<SQL NULL>"},
      {"'[1,2]'::jsonb #> '{2147483648}'", "<SQL NULL>"},
      {"'[1,2]'::jsonb #> '{9223372036854775808}'", "<SQL NULL>"},
      {"'{\"-1\":3}'::jsonb #> '{-1}'", "3"},
      {"'{\"a/b~c\":4}'::jsonb #> '{a/b~c}'", "4"},
      {"'{\"a\":null}'::jsonb #> '{a}'", "null"},
      {"'{\"a\":null}'::jsonb #> '{missing}'", "<SQL NULL>"},
      {"NULL::jsonb #> '{a}'", "<SQL NULL>"},
      {"'{}'::jsonb #> NULL", "<SQL NULL>"},
      {R"('{"a,b":5}'::jsonb #> '{"a,b"}')", "5"},
      {R"('{"NULL":6}'::jsonb #> '{"NULL"}')", "6"},
      {"'{\"NULL\":6}'::jsonb #> '{NULL}'", "<SQL NULL>"},
  };
  for (const auto& item : cases) {
    INFO(item.first);
    REQUIRE((fixture.Values("SELECT " + item.first) == std::vector<std::string>{item.second}));
  }
}

TEST_CASE("a JSON path literal with an extended string prefix decodes its escapes",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  const std::vector<std::pair<std::string, std::string>> cases = {
      {R"('{"a":1}'::jsonb #> E'{\x61}')", "1"},
      {R"('{"a":1}'::jsonb #> E'{\141}')", "1"},
      {R"('{"a,b":2}'::jsonb #> E'{"a\x2cb"}')", "2"},
  };
  for (const auto& item : cases) {
    INFO(item.first);
    REQUIRE((fixture.Values("SELECT " + item.first) == std::vector<std::string>{item.second}));
  }
}

TEST_CASE("an escaped array path element is a key, not the NULL keyword",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  const std::vector<std::pair<std::string, std::string>> cases = {
      {R"('{"NULL":6}'::jsonb #> '{\NULL}')", "6"},
      {R"('{"NULL":6}'::jsonb #> '{\N\ULL}')", "6"},
      {R"('{"a ":1}'::jsonb #> '{a\ }')", "1"},
      {R"('{"NULL":6}'::jsonb #> '{NULL}')", "<SQL NULL>"},
      {R"('{"NULL":6}'::jsonb #> '{ NULL }')", "<SQL NULL>"},
  };
  for (const auto& item : cases) {
    INFO(item.first);
    REQUIRE((fixture.Values("SELECT " + item.first) == std::vector<std::string>{item.second}));
  }
}

TEST_CASE(
    "PostgreSQL JSON existence handles top-level strings and never treats numeric elements as text",
    "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  const std::vector<std::string> expected = {"true",  "true",  "false",     "true",
                                             "false", "false", "<SQL NULL>"};
  REQUIRE((fixture.Values("SELECT v::jsonb ? 'a' FROM (VALUES (0,'{\"a\":null}'),(1,'[\"a\"]'),"
                          "(2,'[1]'),(3,'\"a\"'),(4,'1'),(5,'null'),(6,NULL)) t(i,v) ORDER BY i") ==
           expected));
  REQUIRE((fixture.Values("SELECT '[1]'::jsonb ? '1'") == std::vector<std::string>{"false"}));
}

TEST_CASE("ordinary object paths do not construct a recursive JSON relation",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  const auto rewritten = Rewrite("SELECT payload #> '{timeSegment,segments}' FROM records");
  REQUIRE(
      (rewritten.find("json_extract((payload), '/timeSegment/segments')") != std::string::npos));
  REQUIRE((rewritten.find("__hyleon_jsonb_path") == std::string::npos));
  const auto escaped = Rewrite("SELECT payload #> '{a/b~c}' FROM records");
  REQUIRE((escaped.find("'/a~1b~0c'") != std::string::npos));
  const auto once = Rewrite("SELECT make_document() #> '{a,b}'");
  const auto position = once.find("make_document()");
  REQUIRE((position != std::string::npos));
  REQUIRE((once.find("make_document()", position + 1) == std::string::npos));
  for (const char* const path : {"'{}'", "'{0}'", "'{-1}'", "'{+1}'", "'{01}'", "'{NULL}'",
                                 "'{\" 1\"}'", "'{\"1 \"}'", "'{\"\"}'", "NULL"}) {
    REQUIRE((Rewrite("SELECT payload #> " + std::string(path) + " FROM records")
                 .find("__hyleon_jsonb_path") != std::string::npos));
  }
  JsonFixture fixture;
  for (const char* const doc : {"'null'", "'42'", "'[]'", "'{}'", "NULL"}) {
    REQUIRE((fixture.Values("SELECT " + std::string(doc) + "::jsonb #> '{missing}'") ==
             std::vector<std::string>{"<SQL NULL>"}));
  }
  REQUIRE((fixture.Values("SELECT '{\"a\":{\"b\":null}}'::jsonb #> '{a,b}'") ==
           std::vector<std::string>{"null"}));
}

TEST_CASE(
    "the unchanged annotation LATERAL expression exposes the JSON value under its table alias",
    "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  const auto result = fixture.Values(R"SQL(
    SELECT SUM((segment->>'endTime')::BIGINT - (segment->>'startTime')::BIGINT)
    FROM (VALUES ('{"timeSegment":{"segments":[
      {"createdTime":"2026-11-16","startTime":0,"endTime":12},
      {"createdTime":"2026-11-16","startTime":12,"endTime":20},
      {"startTime":20,"endTime":100}]}}'::jsonb)) AS annotation(anno_detail)
    CROSS JOIN LATERAL jsonb_array_elements(
      COALESCE(annotation.anno_detail #> '{timeSegment,segments}', '[]'::jsonb)
    ) AS segment
    WHERE segment ? 'createdTime' AND segment ? 'startTime' AND segment ? 'endTime'
  )SQL");
  REQUIRE((result == std::vector<std::string>{"20"}));
  REQUIRE((fixture.Values("SELECT segment->>'x' FROM "
                          "jsonb_array_elements('[{\"x\":\"ok\"}]'::jsonb) AS t(segment)") ==
           std::vector<std::string>{"ok"}));
  REQUIRE((fixture.Values("SELECT count(*) FROM jsonb_array_elements(NULL::jsonb)") ==
           std::vector<std::string>{"0"}));
  REQUIRE((fixture.Values("SELECT value IS NULL FROM jsonb_array_elements('[null]'::jsonb)") ==
           std::vector<std::string>{"false"}));
}

TEST_CASE("JSON table expansion uses native unnest without losing values aliases or nulls",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  JsonFixture fixture;
  RequireUnnestRewrite();
  RequireUnnestValues(fixture);
  RequireExistencePredicates(fixture);
  RequireNonArrayDocumentsRejected(fixture);
  RequireArrayEvaluationOnce(fixture);
}

TEST_CASE("unsupported JSON expressions fail instead of changing operator precedence",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][json]") {
  for (const char* const query :
       {"SELECT a || b ? 'x'", "SELECT a + b #> '{x}'", "SELECT j #> paths",
        "SELECT j #> '{a,{b}}'", "SELECT j #>> '{a}'", "SELECT j ?| ARRAY['a']"}) {
    INFO(query);
    const ::hyleon::pgwire::RewriteScope scope{"hyleon"};
    ::hyleon::pgwire::SqlRewriteError failure;
    REQUIRE(Rewrite(query, scope, &failure).empty());
    REQUIRE(failure.has_value());
    if (failure.has_value()) {
      const ::hyleon::pgwire::SqlRewriteFailure& reported = *failure;
      REQUIRE((reported.message ==
               "PostgreSQL JSON operators require atomic or parenthesized operands; "
               "#> currently requires a constant one-dimensional text[] path"));
      REQUIRE((reported.sqlstate == "0A000"));
    }
  }
  for (const char* const query :
       {"SELECT '#> ? ::jsonb' AS literal", "SELECT 1 AS jsonb -- #> ?\n",
        "SELECT $$#> ? ::jsonb$$", "SELECT CAST((SELECT 1 AS jsonb) AS TEXT)",
        "UPDATE t SET payload = '{}'::jsonb", "INSERT INTO t VALUES('{}'::jsonb)",
        "SELECT '{}'::jsonb; SELECT '[]'::jsonb"}) {
    REQUIRE((Rewrite(query) == query));
  }
}

TEST_CASE("report calendar labels and date filters keep the original PostgreSQL format",
          "[pgwire_catalog_compat][pgwire_catalog_compat_json][date]") {
  JsonFixture fixture;
  REQUIRE((fixture.Values("SELECT to_char(DATE '2026-11-16','YYYY-MM-DD')") ==
           std::vector<std::string>{"2026-11-16"}));
  REQUIRE((fixture.Values("SELECT to_char(TIMESTAMPTZ '2026-11-15 20:30:45+00' "
                          "AT TIME ZONE 'Asia/Shanghai','YYYY-MM-DD')") ==
           std::vector<std::string>{"2026-11-16"}));
  REQUIRE((fixture.Values("SELECT to_char(NULL::TIMESTAMP,'YYYY-MM-DD')") ==
           std::vector<std::string>{"<SQL NULL>"}));
  auto unsupported = fixture.connection.Query("SELECT to_char(DATE '2026-11-16','DD/MM/YYYY')");
  REQUIRE((unsupported->HasError()));
}
