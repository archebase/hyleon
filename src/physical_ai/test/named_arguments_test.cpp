#include "catch.hpp"

#include <string>
#include <utility>

#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "named_arguments.hpp"

namespace {

using duckdb::BoundTableFunction;
using duckdb::Identifier;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::TableFunctionBindInput;
using duckdb::TableFunctionRef;
using duckdb::Value;
using duckdb::vector;
using duckdb::physical_ai::BooleanArgument;
using duckdb::physical_ai::DoubleArgument;
using duckdb::physical_ai::GopFramesArgument;
using duckdb::physical_ai::IntegerArgument;
using duckdb::physical_ai::NamedArgument;
using duckdb::physical_ai::StringArgument;

struct BindInputFixture {
  explicit BindInputFixture(vector<Value> values_p)
      : values(std::move(values_p)),
        bind_input(values, named_parameters, input_table_types, input_table_names, nullptr, nullptr,
                   table_function, ref) {}

  BindInputFixture& WithNamed(const Identifier& key, const Value& value) {
    named_parameters.insert(key, value);
    return *this;
  }

  vector<Value> values;
  duckdb::named_argument_map_t named_parameters;
  vector<LogicalType> input_table_types;
  vector<Identifier> input_table_names;
  BoundTableFunction table_function;
  TableFunctionRef ref;
  TableFunctionBindInput bind_input;
};

}

TEST_CASE("a named argument reads the supplied value and reports the fallback otherwise",
          "[named_arguments]") {
  BindInputFixture fixture({});
  fixture.WithNamed(Identifier("mode"), Value("append"));
  fixture.WithNamed(Identifier("limit"), Value::BIGINT(42));
  fixture.WithNamed(Identifier("alpha"), Value::DOUBLE(0.25));
  fixture.WithNamed(Identifier("prefilter"), Value::BOOLEAN(true));
  REQUIRE((StringArgument(fixture.bind_input, "mode", "create") == "append"));
  REQUIRE((StringArgument(fixture.bind_input, "absent", "create") == "create"));
  REQUIRE((IntegerArgument(fixture.bind_input, "limit", 7) == 42));
  REQUIRE((IntegerArgument(fixture.bind_input, "absent", 7) == 7));
  REQUIRE((DoubleArgument(fixture.bind_input, "alpha", 0.5) == 0.25));
  REQUIRE((DoubleArgument(fixture.bind_input, "absent", 0.5) == 0.5));
  REQUIRE(BooleanArgument(fixture.bind_input, "prefilter", false));
  REQUIRE_FALSE(BooleanArgument(fixture.bind_input, "absent", false));
  REQUIRE((NamedArgument(fixture.bind_input, "mode") != nullptr));
  REQUIRE((NamedArgument(fixture.bind_input, "absent") == nullptr));
}

TEST_CASE("a named argument written in another case still resolves", "[named_arguments]") {
  BindInputFixture fixture({});
  fixture.WithNamed(Identifier("Prefilter"), Value::BOOLEAN(true));
  REQUIRE(BooleanArgument(fixture.bind_input, "prefilter", false));
}

TEST_CASE("a NULL named argument counts as absent", "[named_arguments]") {
  BindInputFixture fixture({});
  fixture.WithNamed(Identifier("limit"), Value(nullptr));
  REQUIRE((NamedArgument(fixture.bind_input, "limit") == nullptr));
  REQUIRE((IntegerArgument(fixture.bind_input, "limit", 9) == 9));
}

TEST_CASE("named argument helpers cast wider or narrower values", "[named_arguments]") {
  BindInputFixture fixture({});
  fixture.WithNamed(Identifier("limit"), Value::INTEGER(5));
  fixture.WithNamed(Identifier("flag"), Value::BIGINT(1));
  fixture.WithNamed(Identifier("alpha"), Value::FLOAT(0.5));
  REQUIRE((IntegerArgument(fixture.bind_input, "limit", 0) == 5));
  REQUIRE(BooleanArgument(fixture.bind_input, "flag", false));
  REQUIRE((DoubleArgument(fixture.bind_input, "alpha", 0.0) == 0.5));
}

TEST_CASE("GopFramesArgument reads the second positional value and refuses values below one",
          "[named_arguments]") {
  const BindInputFixture absent({Value("path")});
  REQUIRE((GopFramesArgument(absent.bind_input, 20) == 20));
  const BindInputFixture value({Value("path"), Value::INTEGER(10)});
  REQUIRE((GopFramesArgument(value.bind_input, 20) == 10));
  const BindInputFixture null_value({Value("path"), Value(nullptr)});
  REQUIRE((GopFramesArgument(null_value.bind_input, 5) == 5));
  const BindInputFixture zero({Value("path"), Value::INTEGER(0)});
  REQUIRE_THROWS_AS(GopFramesArgument(zero.bind_input, 20), InvalidInputException);
  try {
    const BindInputFixture negative({Value("path"), Value::INTEGER(-3)});
    GopFramesArgument(negative.bind_input, 20);
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("gop_frames must be at least 1, -3 given") !=
             std::string::npos));
  }
}
