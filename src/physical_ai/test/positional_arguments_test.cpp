#include "catch.hpp"

#include <string>
#include <utility>

#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "positional_arguments.hpp"

namespace {

using duckdb::BoundTableFunction;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::TableFunctionBindInput;
using duckdb::TableFunctionRef;
using duckdb::Value;
using duckdb::vector;
using duckdb::physical_ai::ArgumentBigInt;
using duckdb::physical_ai::ArgumentBool;
using duckdb::physical_ai::ArgumentCastBool;
using duckdb::physical_ai::ArgumentCastString;
using duckdb::physical_ai::ArgumentInt;
using duckdb::physical_ai::ArgumentString;
using duckdb::physical_ai::RequiredArgumentBigInt;
using duckdb::physical_ai::RequiredArgumentCastString;
using duckdb::physical_ai::RequiredArgumentDouble;
using duckdb::physical_ai::RequiredArgumentInt;

struct BindInputFixture {
  explicit BindInputFixture(vector<Value> values_p)
      : values(std::move(values_p)),
        bind_input(values, named_parameters, input_table_types, input_table_names, nullptr, nullptr,
                   table_function, ref) {}

  vector<Value> values;
  duckdb::named_argument_map_t named_parameters;
  vector<LogicalType> input_table_types;
  vector<duckdb::Identifier> input_table_names;
  BoundTableFunction table_function;
  TableFunctionRef ref;
  TableFunctionBindInput bind_input;
};

}

TEST_CASE("ArgumentString reads a positional string value", "[positional_arguments]") {
  const BindInputFixture fixture({Value("alpha"), Value::BIGINT(42)});
  REQUIRE((ArgumentString(fixture.bind_input, 0, "bind") == "alpha"));
  REQUIRE((ArgumentBigInt(fixture.bind_input, 1, "bind") == 42));
}

TEST_CASE("ArgumentBool reads a positional boolean value", "[positional_arguments]") {
  const BindInputFixture fixture({Value::BOOLEAN(true), Value::BOOLEAN(false)});
  REQUIRE(ArgumentBool(fixture.bind_input, 0, "bind"));
  REQUIRE_FALSE(ArgumentBool(fixture.bind_input, 1, "bind"));
}

TEST_CASE("the cast helpers accept a value of a wider or narrower type", "[positional_arguments]") {
  const BindInputFixture fixture({Value::BIGINT(7), Value::INTEGER(9)});
  REQUIRE(ArgumentCastBool(fixture.bind_input, 0, "bind"));
  REQUIRE((ArgumentCastString(fixture.bind_input, 1, "bind") == "9"));
}

TEST_CASE("ArgumentInt reads a positional integer value", "[positional_arguments]") {
  const BindInputFixture fixture({Value::INTEGER(31), Value::INTEGER(-5)});
  REQUIRE((ArgumentInt(fixture.bind_input, 0, "bind") == 31));
  REQUIRE((ArgumentInt(fixture.bind_input, 1, "bind") == -5));
}

TEST_CASE("a positional read past the supplied values names the function",
          "[positional_arguments]") {
  const BindInputFixture fixture({Value("alpha")});
  REQUIRE_THROWS_AS(ArgumentString(fixture.bind_input, 1, "bind"), InvalidInputException);
  REQUIRE_THROWS_AS(ArgumentInt(fixture.bind_input, 3, "bind"), InvalidInputException);
  try {
    ArgumentString(fixture.bind_input, 1, "lance_scan");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what())
                 .find("lance_scan: expected at least 2 positional argument(s), got 1") !=
             std::string::npos));
  }
}

TEST_CASE("ArgumentString renders a NULL positional value as the NULL marker",
          "[positional_arguments]") {
  const BindInputFixture fixture({Value(nullptr)});
  REQUIRE((ArgumentString(fixture.bind_input, 0, "bind") == "NULL"));
}

TEST_CASE("the required helpers read a positional value of the expected type",
          "[positional_arguments]") {
  const BindInputFixture fixture(
      {Value("segment_frames"), Value::INTEGER(31), Value::BIGINT(8), Value::DOUBLE(2.0)});
  REQUIRE((RequiredArgumentCastString(fixture.bind_input, 0, "segment_frames", "episode_id") ==
           "segment_frames"));
  REQUIRE((RequiredArgumentInt(fixture.bind_input, 1, "segment_frames", "channel_id") == 31));
  REQUIRE((RequiredArgumentBigInt(fixture.bind_input, 2, "segment_frames", "start_ns") == 8));
  REQUIRE((RequiredArgumentDouble(fixture.bind_input, 3, "segment_frames", "sample_fps") == 2.0));
}

TEST_CASE("a NULL positional value is refused by the required helpers", "[positional_arguments]") {
  const BindInputFixture fixture({Value(nullptr)});
  REQUIRE_THROWS_AS(
      RequiredArgumentCastString(fixture.bind_input, 0, "segment_frames", "episode_id"),
      InvalidInputException);
  try {
    RequiredArgumentBigInt(fixture.bind_input, 0, "segment_frames", "start_ns");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("segment_frames: start_ns must not be NULL") !=
             std::string::npos));
  }
}

TEST_CASE("a required positional read past the supplied values blames the missing argument",
          "[positional_arguments]") {
  const BindInputFixture fixture({Value("alpha")});
  REQUIRE_THROWS_AS(RequiredArgumentDouble(fixture.bind_input, 1, "segment_frames", "sample_fps"),
                    InvalidInputException);
  try {
    RequiredArgumentInt(fixture.bind_input, 1, "segment_frames", "channel_id");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("segment_frames: channel_id must not be NULL") !=
             std::string::npos));
  }
}
