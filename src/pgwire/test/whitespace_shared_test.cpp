#include "catch.hpp"
#include "pgwire/whitespace.hpp"
#include "whitespace.hpp"

#include <string>
#include <string_view>

TEST_CASE("one compiled unit may hold both whitespace headers", "[whitespace][pgwire]") {
  const std::string_view spaces = " \t\n\v\f\r";
  for (const char c : spaces) {
    REQUIRE((hyleon::pgwire::IsAsciiSpace(c)));
    REQUIRE((hyleon::physical_ai::IsAsciiSpace(c)));
  }
  REQUIRE((!hyleon::pgwire::IsAsciiSpace(static_cast<char>(0x1C))));
  REQUIRE((!hyleon::physical_ai::IsAsciiSpace(static_cast<char>(0x1F))));

  REQUIRE((hyleon::pgwire::TrimSpace("  abc  ") == "abc"));
  REQUIRE((hyleon::physical_ai::TrimSpace("  abc  ") == "abc"));
}

TEST_CASE("both namespaces trim through the one implementation", "[whitespace][pgwire]") {
  const std::string_view wired = " \t\n\v\f\r";
  REQUIRE(hyleon::pgwire::TrimSpace(wired).empty());
  REQUIRE(hyleon::physical_ai::TrimSpace(wired).empty());

  REQUIRE((hyleon::physical_ai::TrimSpaceCopy("  abc  ") == "abc"));
  REQUIRE((hyleon::pgwire::TrimSpaceCopy("  abc  ") == "abc"));

  std::string left = "  abc  ";
  std::string right = "  abc  ";
  REQUIRE((hyleon::pgwire::TrimSpaceInPlace(left) == "abc"));
  REQUIRE((hyleon::physical_ai::TrimSpaceInPlace(right) == "abc"));
  REQUIRE((hyleon::pgwire::TrimTrailingSemicolons("select 1 ; ;") == "select 1"));
  REQUIRE((hyleon::pgwire::TrimTrailingSemicolonsView("  select 1 ; ;  ") == "select 1"));
  REQUIRE(hyleon::pgwire::TrimTrailingSemicolonsView("; ;").empty());
  REQUIRE((hyleon::pgwire::TrimTrailingNewlines("error detail\r\n") == "error detail"));
  REQUIRE((hyleon::pgwire::TrimTrailingNewlines("error detail") == "error detail"));
  REQUIRE(hyleon::pgwire::TrimTrailingNewlines("\n\n").empty());
  REQUIRE(hyleon::pgwire::TrimTrailingNewlines("").empty());
}
