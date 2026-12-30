#include <optional>
#include <string_view>

#include "catch.hpp"
#include "hyleon/common/text/bool_text.hpp"
using namespace ::hyleon::common;
using namespace ::hyleon::common::text;

namespace {

using ::hyleon::common::text::ParseBoolText;

void RequireParsesTo(std::string_view text, bool expected) {
  INFO("text: " << text);
  const std::optional<bool> parsed = ParseBoolText(text);
  REQUIRE(parsed.has_value());
  REQUIRE((parsed.value_or(!expected) == expected));
}

void RequireRejected(std::string_view text) {
  INFO("text: " << text);
  REQUIRE_FALSE(ParseBoolText(text).has_value());
}

}

TEST_CASE("every boolean spelling parses to its value", "[pgwire_bool_text]") {
  for (const char* const spelling : {"true", "on", "yes", "t", "1"}) {
    RequireParsesTo(spelling, true);
  }
  for (const char* const spelling : {"false", "off", "no", "f", "0"}) {
    RequireParsesTo(spelling, false);
  }
}

TEST_CASE("boolean spellings are matched without regard to case", "[pgwire_bool_text]") {
  for (const char* const spelling : {"TRUE", "True", "tRuE", "ON", "On", "YES", "Yes", "T"}) {
    RequireParsesTo(spelling, true);
  }
  for (const char* const spelling : {"FALSE", "False", "fAlSe", "OFF", "Off", "NO", "No", "F"}) {
    RequireParsesTo(spelling, false);
  }
}

TEST_CASE("boolean spellings are the whole text, not a prefix", "[pgwire_bool_text]") {
  RequireRejected("truex");
  RequireRejected("ontrue");
  RequireRejected("yes please");
  RequireRejected("tt");
  RequireRejected("ff");
  RequireRejected("11");
  RequireRejected("00");
  RequireRejected("maybe");
  RequireRejected("2");
  RequireRejected("-1");
}

TEST_CASE("parse rejects an empty string and leaves padding to the caller", "[pgwire_bool_text]") {
  RequireRejected("");
  RequireRejected(" ");
  RequireRejected("\t\n");
  RequireRejected(" true");
  RequireRejected("true ");
  RequireRejected(" on ");
}

TEST_CASE("padded boolean spellings parse through the one option reader", "[pgwire_bool_text]") {
  REQUIRE((ParseBoolTextOption(" true ") == std::optional<bool>(true)));
  REQUIRE((ParseBoolTextOption("\tON\n") == std::optional<bool>(true)));
  REQUIRE((ParseBoolTextOption("  off  ") == std::optional<bool>(false)));
  REQUIRE((ParseBoolTextOption(" 1 ") == std::optional<bool>(true)));
  REQUIRE((ParseBoolTextOption(" 0 ") == std::optional<bool>(false)));
  REQUIRE((ParseBoolTextOption("   ") == std::nullopt));
  REQUIRE((ParseBoolTextOption(" yes no ") == std::nullopt));
}

TEST_CASE("BoolText spells a parsed value the way a setting reads back", "[pgwire_bool_text]") {
  REQUIRE((BoolText(true) == "true"));
  REQUIRE((BoolText(false) == "false"));
  REQUIRE((ParseBoolText(BoolText(true)) == std::optional<bool>(true)));
  REQUIRE((ParseBoolText(BoolText(false)) == std::optional<bool>(false)));
}
