#include "catch.hpp"

#include "duckdb/hyleon/functions/library/function_type_list.hpp"
#include "hyleon/common/text/whitespace.hpp"

#include <string>
#include <string_view>
#include <vector>
namespace duckdb::hyleon::functions::library {}
using namespace duckdb::hyleon::functions::library;
using namespace ::hyleon::common;
using namespace ::hyleon::common::text;

namespace {

constexpr std::string_view kSpaces = " \t\n\v\f\r";

}

TEST_CASE("the space set is the six ASCII layout characters", "[whitespace]") {
  for (const char c : kSpaces) {
    REQUIRE(IsAsciiSpace(c));
  }
  REQUIRE((!IsAsciiSpace('\0')));
  REQUIRE((!IsAsciiSpace('a')));
  REQUIRE((!IsAsciiSpace(';')));
  REQUIRE((!IsAsciiSpace(static_cast<char>(0x1C))));
  REQUIRE((!IsAsciiSpace(static_cast<char>(0x1D))));
  REQUIRE((!IsAsciiSpace(static_cast<char>(0x1E))));
  REQUIRE((!IsAsciiSpace(static_cast<char>(0x1F))));
}

TEST_CASE("trimming strips every leading and trailing space", "[whitespace]") {
  REQUIRE(TrimSpace("").empty());
  REQUIRE(TrimSpace(" \t\n\v\f\r ").empty());
  REQUIRE((TrimSpace("abc") == "abc"));
  REQUIRE((TrimSpace("  abc") == "abc"));
  REQUIRE((TrimSpace("abc  ") == "abc"));
  REQUIRE((TrimSpace("\t\n\v\f\rabc \t\n\v\f\r") == "abc"));
  REQUIRE((TrimSpace("  a b  ") == "a b"));
  REQUIRE(TrimSpace(" \t\n\v\f\r").empty());
  const std::string wrapped = " " + std::string("\x1C") + "abc" + "\x1D" + " ";
  REQUIRE((TrimSpace(wrapped) == std::string("\x1C") + "abc" + "\x1D"));
  const std::string records = std::string("\x1C") + "abc" + "\x1F";
  REQUIRE((TrimSpace(records) == std::string(records)));
}

TEST_CASE("a trimmed copy owns its bytes", "[whitespace]") {
  REQUIRE((TrimSpaceCopy("  abc  ") == "abc"));
  REQUIRE(TrimSpaceCopy(" \t\n\v\f\r ").empty());
  const std::string separator_led = std::string("\x1C") + "abc";
  REQUIRE((TrimSpaceCopy(separator_led) == std::string(separator_led)));
}

TEST_CASE("a type list entry is split on the spaces around its commas", "[whitespace]") {
  const std::vector<std::string> spaced = SplitTypeList("  INTEGER ,  BIGINT  ");
  REQUIRE((spaced == std::vector<std::string>{"INTEGER", "BIGINT"}));
  REQUIRE((SplitTypeList("INTEGER,\vBIGINT") == std::vector<std::string>{"INTEGER", "BIGINT"}));
  REQUIRE((SplitTypeList("INTEGER,\fBIGINT\f") == std::vector<std::string>{"INTEGER", "BIGINT"}));
  REQUIRE(SplitTypeList(" \t\n\v\f\r ").empty());
}
