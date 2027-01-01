#include <string>
#include <string_view>

#include "catch.hpp"
#include "hyleon/common/text/ascii_case.hpp"

using namespace ::hyleon::common;

namespace {

using ::hyleon::common::ContainsFold;
using ::hyleon::common::EqualFold;
using ::hyleon::common::FoldAscii;
using ::hyleon::common::IsAsciiLetter;
using ::hyleon::common::IsAsciiLower;
using ::hyleon::common::IsAsciiUpper;
using ::hyleon::common::StartsWithFold;
using ::hyleon::common::UnfoldAscii;

void RequireUpperRangeFolds() {
  for (char c = 'A'; c <= 'Z'; c++) {
    INFO(c);
    REQUIRE((FoldAscii(c) == static_cast<char>(c - 'A' + 'a')));
    REQUIRE((UnfoldAscii(c) == c));
    REQUIRE((FoldAscii(UnfoldAscii(c)) == FoldAscii(c)));
  }
}

void RequireLowerRangeFolds() {
  for (char c = 'a'; c <= 'z'; c++) {
    INFO(c);
    REQUIRE((UnfoldAscii(c) == static_cast<char>(c - 'a' + 'A')));
    REQUIRE((FoldAscii(c) == c));
    REQUIRE((UnfoldAscii(FoldAscii(c)) == UnfoldAscii(c)));
  }
}

TEST_CASE("ascii case folding maps only the ASCII letter ranges",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  RequireUpperRangeFolds();
  RequireLowerRangeFolds();
  REQUIRE((FoldAscii(static_cast<char>(0xE4)) == static_cast<char>(0xE4)));
  REQUIRE((UnfoldAscii(static_cast<char>(0xC4)) == static_cast<char>(0xC4)));
}

TEST_CASE("ascii case folding leaves every non-letter byte alone",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  const std::string_view others = "0123456789-_.@:/ \x7f";
  for (const char c : others) {
    INFO(c);
    REQUIRE((FoldAscii(c) == c));
    REQUIRE((UnfoldAscii(c) == c));
  }
}

TEST_CASE("the ASCII letter predicates accept only the two letter ranges",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  for (int value = 0; value <= 0xFF; value++) {
    const auto byte = static_cast<char>(static_cast<unsigned char>(value));
    INFO(value);
    REQUIRE((IsAsciiUpper(byte) == (byte >= 'A' && byte <= 'Z')));
    REQUIRE((IsAsciiLower(byte) == (byte >= 'a' && byte <= 'z')));
    REQUIRE((IsAsciiLetter(byte) == (IsAsciiUpper(byte) || IsAsciiLower(byte))));
  }
}

TEST_CASE("FoldAscii and UnfoldAscii fold a whole string",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  REQUIRE((FoldAscii("AbC-1_zZ") == "abc-1_zz"));
  REQUIRE((UnfoldAscii("AbC-1_zZ") == "ABC-1_ZZ"));
  REQUIRE(FoldAscii("").empty());
  REQUIRE(UnfoldAscii("").empty());
  REQUIRE((FoldAscii("already") == "already"));
  REQUIRE((UnfoldAscii("ALREADY") == "ALREADY"));
}

TEST_CASE("EqualFold compares without regard to ASCII letter case",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  REQUIRE(EqualFold("select", "SELECT"));
  REQUIRE(EqualFold("MiXeD 1", "mixed 1"));
  REQUIRE(EqualFold("", ""));
  REQUIRE_FALSE(EqualFold("select", "selects"));
  REQUIRE_FALSE(EqualFold("select", "selec"));
  REQUIRE_FALSE(EqualFold("a-b", "a_b"));
  REQUIRE_FALSE(
      EqualFold(std::string(1, static_cast<char>(0xE4)), std::string(1, static_cast<char>(0xC4))));
}

TEST_CASE("StartsWithFold compares a prefix without regard to case",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  REQUIRE(StartsWithFold("CREATE TABLE", "create"));
  REQUIRE(StartsWithFold("create table", "CREATE"));
  REQUIRE(StartsWithFold("anything", ""));
  REQUIRE_FALSE(StartsWithFold("CREATE", "create table"));
  REQUIRE_FALSE(StartsWithFold("SELECT", "CREATE"));
  REQUIRE_FALSE(StartsWithFold("", "x"));
}

TEST_CASE("ContainsFold searches without regard to case",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  REQUIRE(ContainsFold("has JSONB here", "jsonb"));
  REQUIRE(ContainsFold("JSONB", "jsonb"));
  REQUIRE(ContainsFold("then numeric type", "NUMERIC"));
  REQUIRE_FALSE(ContainsFold("nothing", "jsonb"));
  REQUIRE_FALSE(ContainsFold("json", "jsonb"));
  REQUIRE_FALSE(ContainsFold("anything", ""));
  REQUIRE_FALSE(ContainsFold("", "x"));
}

}
