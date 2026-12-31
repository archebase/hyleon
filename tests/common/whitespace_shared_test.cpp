#include "catch.hpp"
#include "hyleon/common/text/whitespace.hpp"

#include <string>
#include <string_view>
using namespace ::hyleon::common;
using namespace ::hyleon::common;

TEST_CASE("one compiled unit may hold both whitespace headers", "[whitespace][pgwire]") {
  const std::string_view spaces = " \t\n\v\f\r";
  for (const char c : spaces) {
    REQUIRE((::hyleon::common::IsAsciiSpace(c)));
    REQUIRE((::hyleon::common::IsAsciiSpace(c)));
  }
  REQUIRE((!::hyleon::common::IsAsciiSpace(static_cast<char>(0x1C))));
  REQUIRE((!::hyleon::common::IsAsciiSpace(static_cast<char>(0x1F))));

  REQUIRE((::hyleon::common::TrimSpace("  abc  ") == "abc"));
  REQUIRE((::hyleon::common::TrimSpace("  abc  ") == "abc"));
}

TEST_CASE("both namespaces trim through the one implementation", "[whitespace][pgwire]") {
  const std::string_view wired = " \t\n\v\f\r";
  REQUIRE(::hyleon::common::TrimSpace(wired).empty());
  REQUIRE(::hyleon::common::TrimSpace(wired).empty());

  REQUIRE((::hyleon::common::TrimSpaceCopy("  abc  ") == "abc"));
  REQUIRE((::hyleon::common::TrimSpaceCopy("  abc  ") == "abc"));

  std::string left = "  abc  ";
  std::string right = "  abc  ";
  REQUIRE((::hyleon::common::TrimSpaceInPlace(left) == "abc"));
  REQUIRE((::hyleon::common::TrimSpaceInPlace(right) == "abc"));
  REQUIRE((::hyleon::common::TrimTrailingSemicolons("select 1 ; ;") == "select 1"));
  REQUIRE((::hyleon::common::TrimTrailingSemicolonsView("  select 1 ; ;  ") == "select 1"));
  REQUIRE(::hyleon::common::TrimTrailingSemicolonsView("; ;").empty());
  REQUIRE((::hyleon::common::TrimTrailingNewlines("error detail\r\n") == "error detail"));
  REQUIRE((::hyleon::common::TrimTrailingNewlines("error detail") == "error detail"));
  REQUIRE(::hyleon::common::TrimTrailingNewlines("\n\n").empty());
  REQUIRE(::hyleon::common::TrimTrailingNewlines("").empty());
}
