#include "catch.hpp"
#include "hyleon/common/text/whitespace.hpp"

#include <string>
#include <string_view>
using namespace ::hyleon::common;
using namespace ::hyleon::common::text;

TEST_CASE("one compiled unit may hold both whitespace headers", "[whitespace][pgwire]") {
  const std::string_view spaces = " \t\n\v\f\r";
  for (const char c : spaces) {
    REQUIRE((::hyleon::common::text::IsAsciiSpace(c)));
    REQUIRE((::hyleon::common::text::IsAsciiSpace(c)));
  }
  REQUIRE((!::hyleon::common::text::IsAsciiSpace(static_cast<char>(0x1C))));
  REQUIRE((!::hyleon::common::text::IsAsciiSpace(static_cast<char>(0x1F))));

  REQUIRE((::hyleon::common::text::TrimSpace("  abc  ") == "abc"));
  REQUIRE((::hyleon::common::text::TrimSpace("  abc  ") == "abc"));
}

TEST_CASE("both namespaces trim through the one implementation", "[whitespace][pgwire]") {
  const std::string_view wired = " \t\n\v\f\r";
  REQUIRE(::hyleon::common::text::TrimSpace(wired).empty());
  REQUIRE(::hyleon::common::text::TrimSpace(wired).empty());

  REQUIRE((::hyleon::common::text::TrimSpaceCopy("  abc  ") == "abc"));
  REQUIRE((::hyleon::common::text::TrimSpaceCopy("  abc  ") == "abc"));

  std::string left = "  abc  ";
  std::string right = "  abc  ";
  REQUIRE((::hyleon::common::text::TrimSpaceInPlace(left) == "abc"));
  REQUIRE((::hyleon::common::text::TrimSpaceInPlace(right) == "abc"));
  REQUIRE((::hyleon::common::text::TrimTrailingSemicolons("select 1 ; ;") == "select 1"));
  REQUIRE((::hyleon::common::text::TrimTrailingSemicolonsView("  select 1 ; ;  ") == "select 1"));
  REQUIRE(::hyleon::common::text::TrimTrailingSemicolonsView("; ;").empty());
  REQUIRE((::hyleon::common::text::TrimTrailingNewlines("error detail\r\n") == "error detail"));
  REQUIRE((::hyleon::common::text::TrimTrailingNewlines("error detail") == "error detail"));
  REQUIRE(::hyleon::common::text::TrimTrailingNewlines("\n\n").empty());
  REQUIRE(::hyleon::common::text::TrimTrailingNewlines("").empty());
}
