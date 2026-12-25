#include "catch.hpp"

#include "json_reader.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace {

using duckdb::physical_ai::DecodeIndexColumnsJson;
using duckdb::physical_ai::ForEachJSONArrayItem;
using duckdb::physical_ai::ForEachJSONObjectField;
using duckdb::physical_ai::FormatJSONError;
using duckdb::physical_ai::JSONDocument;
using duckdb::physical_ai::JSONField;
using duckdb::physical_ai::JSONIsArray;
using duckdb::physical_ai::JSONIsObject;
using duckdb::physical_ai::JSONWriteArena;
using duckdb::physical_ai::TryReadJSONInt64;
using duckdb::physical_ai::TryReadJSONItems;
using duckdb::physical_ai::TryReadJSONString;
using duckdb::physical_ai::TryReadJSONStringArray;
using duckdb::physical_ai::TryReadJSONStringField;

}

TEST_CASE("JSONDocument reports a parse error instead of returning a root", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse("{\"name\":", 0, error);
  REQUIRE_FALSE(static_cast<bool>(document));
  REQUIRE((document.Root() == nullptr));
  REQUIRE_FALSE(FormatJSONError(error).empty());
}

TEST_CASE("JSONDocument keeps a parsed object root alive until it goes out of scope",
          "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"({"name": "value"})", 0, error);
  REQUIRE(static_cast<bool>(document));
  REQUIRE((document.Root() != nullptr));
}

TEST_CASE("TryReadJSONStringField reads only string fields off an object", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"({"name": "value", "count": 3})", 0, error);
  REQUIRE(static_cast<bool>(document));
  auto* root = document.Root();
  std::string name;
  REQUIRE(TryReadJSONStringField(root, "name", name));
  REQUIRE((name == "value"));
  std::string count;
  REQUIRE_FALSE(TryReadJSONStringField(root, "count", count));
  REQUIRE(count.empty());
  REQUIRE_FALSE(TryReadJSONStringField(root, "missing", count));
  REQUIRE_FALSE(TryReadJSONStringField(nullptr, "missing", count));
  REQUIRE((JSONField(root, "count") != nullptr));
  REQUIRE((JSONField(root, "missing") == nullptr));
  REQUIRE((JSONField(nullptr, "name") == nullptr));
}

TEST_CASE("TryReadJSONString reads only string values", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"(["value", "", 3, null, true, {}])", 0, error);
  REQUIRE(static_cast<bool>(document));
  auto* items = document.Root();
  std::vector<std::optional<std::string>> strings;
  ForEachJSONArrayItem(
      items, [&](duckdb_yyjson::yyjson_val* item) { strings.push_back(TryReadJSONString(item)); });
  REQUIRE((strings == std::vector<std::optional<std::string>>{
                          "value", "", std::nullopt, std::nullopt, std::nullopt, std::nullopt}));
  REQUIRE_FALSE(TryReadJSONString(nullptr).has_value());
}

TEST_CASE("JSONIsArray accepts only JSON arrays", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"([[1], {"a": 1}, "[]", 3, null, true])", 0, error);
  REQUIRE(static_cast<bool>(document));
  auto* items = document.Root();
  std::vector<bool> verdicts;
  ForEachJSONArrayItem(
      items, [&](duckdb_yyjson::yyjson_val* item) { verdicts.push_back(JSONIsArray(item)); });
  REQUIRE((verdicts == std::vector<bool>{true, false, false, false, false, false}));
  REQUIRE_FALSE(JSONIsArray(nullptr));
}

TEST_CASE("JSONWriteArena serializes a parsed value and reports failure on null input",
          "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"({"name": "value"})", 0, error);
  REQUIRE(static_cast<bool>(document));
  const JSONWriteArena arena;
  REQUIRE((arena.Write(document.Root(), 0) == std::optional<std::string>(R"({"name":"value"})")));
  REQUIRE_FALSE(arena.Write(static_cast<duckdb_yyjson::yyjson_val*>(nullptr), 0).has_value());
}

TEST_CASE("DecodeIndexColumnsJson reads the column list from a JSON string array",
          "[json_reader]") {
  REQUIRE((DecodeIndexColumnsJson(R"(["id"])") == "id"));
  REQUIRE((DecodeIndexColumnsJson(R"(["left_struct.value"])") == "left_struct.value"));
  REQUIRE((DecodeIndexColumnsJson(R"(["a\"b"])") == "a\"b"));
  REQUIRE((DecodeIndexColumnsJson(R"(["a\\b"])") == "a\\b"));
  REQUIRE((DecodeIndexColumnsJson(R"(["a\tb"])") == "a\tb"));
  REQUIRE((DecodeIndexColumnsJson(R"(["a\u0041b"])") == "aAb"));
  REQUIRE((DecodeIndexColumnsJson(R"([ "a" , "b" ])") == "a, b"));
  REQUIRE((DecodeIndexColumnsJson(R"(["a"])") == "a"));
}

TEST_CASE("DecodeIndexColumnsJson passes through text that is not a JSON string array",
          "[json_reader]") {
  REQUIRE(DecodeIndexColumnsJson("").empty());
  REQUIRE((DecodeIndexColumnsJson("  id  ") == "id"));
  REQUIRE((DecodeIndexColumnsJson("id") == "id"));
  REQUIRE((DecodeIndexColumnsJson("left_struct.value") == "left_struct.value"));
  REQUIRE(DecodeIndexColumnsJson("[]").empty());
  REQUIRE((DecodeIndexColumnsJson("[\"a\", 1]") == "[\"a\", 1]"));
  REQUIRE((DecodeIndexColumnsJson("{\"a\": 1}") == "{\"a\": 1}"));
}

TEST_CASE("TryReadJSONInt64 reads signed and unsigned JSON integers that fit in int64",
          "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document =
      JSONDocument::Parse(R"([0,-5,42,9223372036854775807,-9223372036854775808])", 0, error);
  REQUIRE(static_cast<bool>(document));
  auto* items = document.Root();
  std::vector<std::optional<int64_t>> values;
  ForEachJSONArrayItem(
      items, [&](duckdb_yyjson::yyjson_val* item) { values.push_back(TryReadJSONInt64(item)); });
  REQUIRE((values == std::vector<std::optional<int64_t>>{0, -5, 42, 9223372036854775807LL,
                                                         -9223372036854775807LL - 1}));
}

TEST_CASE("TryReadJSONInt64 refuses values that do not fit in a signed int64", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"([9223372036854775808,"x",1.5,null,true])", 0, error);
  REQUIRE(static_cast<bool>(document));
  auto* items = document.Root();
  ForEachJSONArrayItem(items, [&](duckdb_yyjson::yyjson_val* item) {
    REQUIRE_FALSE(TryReadJSONInt64(item).has_value());
  });
  REQUIRE_FALSE(TryReadJSONInt64(nullptr).has_value());
}

TEST_CASE("ForEachJSONArrayItem visits every item of an array and nothing else", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"(["a", 2, null, {"b": true}])", 0, error);
  REQUIRE(static_cast<bool>(document));
  std::vector<std::string> items;
  ForEachJSONArrayItem(document.Root(), [&](duckdb_yyjson::yyjson_val* item) {
    items.push_back(JSONIsObject(item) ? "object" : TryReadJSONString(item).value_or("other"));
  });
  REQUIRE((items == std::vector<std::string>{"a", "other", "other", "object"}));
  ForEachJSONArrayItem(nullptr, [&](duckdb_yyjson::yyjson_val*) { FAIL("visited a null array"); });
  duckdb_yyjson::yyjson_read_err object_error{};
  const auto object = JSONDocument::Parse(R"({"a": 1})", 0, object_error);
  REQUIRE(static_cast<bool>(object));
  ForEachJSONArrayItem(object.Root(),
                       [&](duckdb_yyjson::yyjson_val*) { FAIL("visited an object"); });
}

TEST_CASE("ForEachJSONObjectField visits every field with its key and value", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(
      R"({"id": 7, "name": "alpha", "nested": {"x": 1}, "empty": null})", 0, error);
  REQUIRE(static_cast<bool>(document));
  std::vector<std::string> fields;
  ForEachJSONObjectField(document.Root(), [&](std::string_view key,
                                              duckdb_yyjson::yyjson_val* value) {
    fields.push_back(std::string(key) + "=" + std::to_string(TryReadJSONInt64(value).value_or(-1)));
  });
  REQUIRE((fields == std::vector<std::string>{"id=7", "name=-1", "nested=-1", "empty=-1"}));
  ForEachJSONObjectField(nullptr, [&](std::string_view, duckdb_yyjson::yyjson_val*) {
    FAIL("visited a null object");
  });
  duckdb_yyjson::yyjson_read_err array_error{};
  const auto array = JSONDocument::Parse(R"([1, 2])", 0, array_error);
  REQUIRE(static_cast<bool>(array));
  ForEachJSONObjectField(array.Root(), [&](std::string_view, duckdb_yyjson::yyjson_val*) {
    FAIL("visited an array");
  });
}

TEST_CASE("JSONIsObject accepts only JSON objects", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"([{"a": 1}, [1], "{}", null, true])", 0, error);
  REQUIRE(static_cast<bool>(document));
  std::vector<bool> verdicts;
  ForEachJSONArrayItem(document.Root(), [&](duckdb_yyjson::yyjson_val* item) {
    verdicts.push_back(JSONIsObject(item));
  });
  REQUIRE((verdicts == std::vector<bool>{true, false, false, false, false}));
  REQUIRE_FALSE(JSONIsObject(nullptr));
  duckdb_yyjson::yyjson_read_err object_error{};
  const auto object = JSONDocument::Parse(R"({"a": 1})", 0, object_error);
  REQUIRE(static_cast<bool>(object));
  REQUIRE(JSONIsObject(object.Root()));
}

TEST_CASE("TryReadJSONItems reads every array item or refuses the whole array", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"(["a", "b", "", "c"])", 0, error);
  REQUIRE(static_cast<bool>(document));
  const auto items = TryReadJSONItems<std::string>(
      document.Root(), [](duckdb_yyjson::yyjson_val* item) { return TryReadJSONString(item); });
  REQUIRE((items == std::vector<std::string>{"a", "b", "", "c"}));
  REQUIRE_FALSE(TryReadJSONItems<std::string>(nullptr, [](duckdb_yyjson::yyjson_val* item) {
                  return TryReadJSONString(item);
                }).has_value());
  duckdb_yyjson::yyjson_read_err object_error{};
  const auto object = JSONDocument::Parse(R"({"a": 1})", 0, object_error);
  REQUIRE(static_cast<bool>(object));
  REQUIRE_FALSE(TryReadJSONItems<std::string>(object.Root(), [](duckdb_yyjson::yyjson_val* item) {
                  return TryReadJSONString(item);
                }).has_value());
  duckdb_yyjson::yyjson_read_err mixed_error{};
  const auto mixed = JSONDocument::Parse(R"(["a", 1])", 0, mixed_error);
  REQUIRE(static_cast<bool>(mixed));
  REQUIRE_FALSE(TryReadJSONItems<std::string>(mixed.Root(), [](duckdb_yyjson::yyjson_val* item) {
                  return TryReadJSONString(item);
                }).has_value());
}

TEST_CASE("TryReadJSONStringArray joins the strings of a JSON string array", "[json_reader]") {
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = JSONDocument::Parse(R"(["a", "b", "c"])", 0, error);
  REQUIRE(static_cast<bool>(document));
  REQUIRE((TryReadJSONStringArray(document.Root(), ", ") == std::optional<std::string>("a, b, c")));
  REQUIRE_FALSE(TryReadJSONStringArray(nullptr, ", ").has_value());
  duckdb_yyjson::yyjson_read_err mixed_error{};
  const auto mixed = JSONDocument::Parse(R"(["a", 1])", 0, mixed_error);
  REQUIRE(static_cast<bool>(mixed));
  REQUIRE_FALSE(TryReadJSONStringArray(mixed.Root(), ", ").has_value());
}
