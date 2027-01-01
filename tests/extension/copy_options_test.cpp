#include "catch.hpp"

#include <string>

#include "duckdb/common/types/value.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "hyleon/extension/copy_options.hpp"

using namespace hyleon::extension;

namespace {

using duckdb::CopyInfo;
using duckdb::Identifier;
using duckdb::InternalException;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::Value;
using duckdb::vector;

}

TEST_CASE("copy option readers share missing, empty and null fallbacks", "[copy_options]") {
  CopyInfo info;
  REQUIRE((StringOption(info, "text", "fallback") == "fallback"));
  REQUIRE((IntegerOption(info, "count", 7) == 7));
  REQUIRE((DoubleOption(info, "scale", 1.5) == 1.5));
  REQUIRE_FALSE(BoolOption(info, "flag"));
  for (const char* name : {"text", "count", "scale", "flag"}) {
    info.options[Identifier(name)] = vector<Value>();
    REQUIRE((StringOption(info, name, "fallback") == "fallback"));
    REQUIRE((IntegerOption(info, name, 7) == 7));
    REQUIRE((DoubleOption(info, name, 1.5) == 1.5));
    REQUIRE_FALSE(BoolOption(info, name));
    info.options[Identifier(name)] = {Value()};
    REQUIRE((StringOption(info, name, "fallback") == "fallback"));
    REQUIRE((IntegerOption(info, name, 7) == 7));
    REQUIRE((DoubleOption(info, name, 1.5) == 1.5));
    REQUIRE_FALSE(BoolOption(info, name));
  }
  info.options[Identifier("text")] = {Value("value")};
  info.options[Identifier("count")] = {Value::BIGINT(42)};
  info.options[Identifier("scale")] = {Value::DOUBLE(2.5)};
  info.options[Identifier("flag")] = {Value::BOOLEAN(true)};
  REQUIRE((StringOption(info, "text", "fallback") == "value"));
  REQUIRE((IntegerOption(info, "count", 7) == 42));
  REQUIRE((DoubleOption(info, "scale", 1.5) == 2.5));
  REQUIRE(BoolOption(info, "flag"));
}

TEST_CASE("copy option table reads declared names and rejects unknown ones", "[copy_options]") {
  const CopyOptionTable table = {
      {"text", LogicalType::VARCHAR},
      {"count", LogicalType::BIGINT},
      {"flag", LogicalType::BOOLEAN},
  };
  CopyInfo info;
  info.options[Identifier("text")] = {Value("value")};
  info.options[Identifier("count")] = {Value::BIGINT(42)};
  info.options[Identifier("flag")] = {Value::BOOLEAN(true)};
  REQUIRE((table.Read(info, "text", "fallback") == "value"));
  REQUIRE((table.Read(info, "count", 7) == 42));
  REQUIRE(table.Read(info, "flag"));
  REQUIRE_THROWS_AS(table.Read(info, "missing", "fallback"), InternalException);
}

TEST_CASE("bounded copy option readers keep their inclusive range checks", "[copy_options]") {
  CopyInfo info;
  info.options[Identifier("count")] = {Value::BIGINT(5)};
  info.options[Identifier("scale")] = {Value::DOUBLE(1.5)};
  REQUIRE((BoundedIntegerOption(info, "count", 0, 5, 5) == 5));
  REQUIRE((BoundedDoubleOption(info, "scale", 0, 1.5, 1.5) == 1.5));
  REQUIRE_THROWS_AS(BoundedIntegerOption(info, "count", 0, 6, 9), InvalidInputException);
  REQUIRE_THROWS_AS(BoundedDoubleOption(info, "scale", 0, 2, 3), InvalidInputException);
  const CopyInfo empty;
  REQUIRE((BoundedIntegerOption(empty, "count", 4, 0, 10) == 4));
  REQUIRE((BoundedDoubleOption(empty, "scale", 0.5, 0, 1) == 0.5));
}
