#include "catch.hpp"

#include <string>
#include <vector>

#include "json_support.hpp"

namespace {

using duckdb::physical_ai::JsonQuote;
using duckdb::physical_ai::JsonQuotedArray;

}

TEST_CASE("JsonQuotedArray renders strings as one escaped JSON array", "[json_support]") {
  REQUIRE((JsonQuotedArray(std::vector<std::string>{}) == "[]"));
  REQUIRE((JsonQuotedArray(std::vector<std::string>{"a", "b"}) == "[\"a\",\"b\"]"));
}

TEST_CASE("JsonQuotedArray escapes every element it writes", "[json_support]") {
  REQUIRE((JsonQuotedArray(std::vector<std::string>{"a\"b", "c\\d", "e\nf"}) ==
           "[\"a\\\"b\",\"c\\\\d\",\"e\\nf\"]"));
  REQUIRE((JsonQuotedArray(std::vector<std::string>{std::string("a\0b", 3)}) == "[\"a\\u0000b\"]"));
}

TEST_CASE("JsonQuotedArray leaves empty strings quoted", "[json_support]") {
  REQUIRE((JsonQuotedArray(std::vector<std::string>{"", "x"}) == "[\"\",\"x\"]"));
  REQUIRE((JsonQuotedArray(std::vector<std::string>{""}) == "[\"\"]"));
  REQUIRE((JsonQuote("") == "\"\""));
}
