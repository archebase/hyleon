#include <cstdint>
#include <limits>
#include <string_view>

#include "catch.hpp"
#include "pgwire/numeric_text.hpp"

namespace {

using hyleon::pgwire::IsDecimalDigit;
using hyleon::pgwire::IsDecimalDigits;
using hyleon::pgwire::IsDecimalIntegerText;
using hyleon::pgwire::ParseDecimalInteger;
using hyleon::pgwire::ParseDecimalReal;

template <typename T>
bool ParsesTo(std::string_view text, T expected) {
  T parsed = 0;
  if (!ParseDecimalInteger(text, parsed)) {
    return false;
  }
  return parsed == expected;
}

template <typename T>
bool Rejects(std::string_view text) {
  T parsed = 0;
  return !ParseDecimalInteger(text, parsed);
}

bool ParsesSecondsTo(std::string_view text, double expected) {
  double parsed = 0;
  if (!ParseDecimalReal(text, parsed)) {
    return false;
  }
  return parsed == expected;
}

}

TEST_CASE("a decimal digit is one of the ten ASCII digits", "[pgwire_numeric_text]") {
  for (char c = '0'; c <= '9'; c++) {
    REQUIRE(IsDecimalDigit(c));
  }
  for (const char c : std::string_view("aZ ./+-_\t\x7f")) {
    INFO("character: " << c);
    REQUIRE_FALSE(IsDecimalDigit(c));
  }
}

TEST_CASE("decimal integer text is a non-empty run of ASCII digits", "[pgwire_numeric_text]") {
  REQUIRE(IsDecimalIntegerText("0"));
  REQUIRE(IsDecimalIntegerText("7"));
  REQUIRE(IsDecimalIntegerText("000"));
  REQUIRE(IsDecimalIntegerText("9223372036854775807"));
  REQUIRE_FALSE(IsDecimalIntegerText(""));
  REQUIRE_FALSE(IsDecimalIntegerText("-1"));
  REQUIRE_FALSE(IsDecimalIntegerText("+1"));
  REQUIRE_FALSE(IsDecimalIntegerText(" 12"));
  REQUIRE_FALSE(IsDecimalIntegerText("12 "));
  REQUIRE_FALSE(IsDecimalIntegerText("12abc"));
  REQUIRE_FALSE(IsDecimalIntegerText("1.0"));
  REQUIRE_FALSE(IsDecimalIntegerText("0x10"));
  REQUIRE_FALSE(IsDecimalIntegerText("1e3"));
}

TEST_CASE("a run of no digits at all is a run of digits but not an integer",
          "[pgwire_numeric_text]") {
  REQUIRE(IsDecimalDigits(""));
  REQUIRE_FALSE(IsDecimalIntegerText(""));
  REQUIRE(IsDecimalDigits("000"));
  REQUIRE_FALSE(IsDecimalDigits("12abc"));
}

TEST_CASE("an unsigned decimal integer reads every digit and nothing else",
          "[pgwire_numeric_text]") {
  REQUIRE(ParsesTo<uint64_t>("0", 0));
  REQUIRE(ParsesTo<uint64_t>("000", 0));
  REQUIRE(ParsesTo<uint64_t>("42", 42));
  REQUIRE(ParsesTo<uint64_t>("9223372036854775807", 9223372036854775807ULL));
  REQUIRE(ParsesTo<uint64_t>("18446744073709551615", std::numeric_limits<uint64_t>::max()));
  REQUIRE(ParsesTo<uint32_t>("4294967295", std::numeric_limits<uint32_t>::max()));
}

TEST_CASE("an unsigned decimal integer rejects signs, whitespace and trailing text",
          "[pgwire_numeric_text]") {
  REQUIRE(Rejects<uint64_t>(""));
  REQUIRE(Rejects<uint64_t>("+1"));
  REQUIRE(Rejects<uint64_t>("-1"));
  REQUIRE(Rejects<uint64_t>("-0"));
  REQUIRE(Rejects<uint64_t>("+0"));
  REQUIRE(Rejects<uint64_t>(" 1"));
  REQUIRE(Rejects<uint64_t>("1 "));
  REQUIRE(Rejects<uint64_t>("\t1\n"));
  REQUIRE(Rejects<uint64_t>("12abc"));
  REQUIRE(Rejects<uint64_t>("1.0"));
  REQUIRE(Rejects<uint64_t>("0x10"));
  REQUIRE(Rejects<uint64_t>("1e3"));
  REQUIRE(Rejects<uint64_t>("1,000"));
}

TEST_CASE("an unsigned decimal integer fails one digit past its upper bound",
          "[pgwire_numeric_text]") {
  REQUIRE(Rejects<uint64_t>("18446744073709551616"));
  REQUIRE(Rejects<uint64_t>("99999999999999999999999"));
  REQUIRE(Rejects<uint32_t>("4294967296"));
  REQUIRE(Rejects<uint32_t>("42949672950"));
}

TEST_CASE("a signed decimal integer reads both signs and both bounds", "[pgwire_numeric_text]") {
  REQUIRE(ParsesTo<int64_t>("0", 0));
  REQUIRE(ParsesTo<int64_t>("-0", 0));
  REQUIRE(ParsesTo<int64_t>("+0", 0));
  REQUIRE(ParsesTo<int64_t>("000", 0));
  REQUIRE(ParsesTo<int64_t>("-7", -7));
  REQUIRE(ParsesTo<int64_t>("+7", 7));
  REQUIRE(ParsesTo<int64_t>("-15", -15));
  REQUIRE(ParsesTo<int64_t>("9223372036854775807", std::numeric_limits<int64_t>::max()));
  REQUIRE(ParsesTo<int64_t>("-9223372036854775808", std::numeric_limits<int64_t>::min()));
  REQUIRE(ParsesTo<int32_t>("2147483647", std::numeric_limits<int32_t>::max()));
  REQUIRE(ParsesTo<int32_t>("-2147483648", std::numeric_limits<int32_t>::min()));
  REQUIRE(ParsesTo<int16_t>("32767", std::numeric_limits<int16_t>::max()));
  REQUIRE(ParsesTo<int16_t>("-32768", std::numeric_limits<int16_t>::min()));
  REQUIRE(ParsesTo<int8_t>("127", std::numeric_limits<int8_t>::max()));
  REQUIRE(ParsesTo<int8_t>("-128", std::numeric_limits<int8_t>::min()));
}

TEST_CASE("a signed decimal integer fails one digit past its bounds", "[pgwire_numeric_text]") {
  REQUIRE(Rejects<int64_t>("9223372036854775808"));
  REQUIRE(Rejects<int64_t>("-9223372036854775809"));
  REQUIRE(Rejects<int64_t>("99999999999999999999999"));
  REQUIRE(Rejects<int32_t>("2147483648"));
  REQUIRE(Rejects<int32_t>("-2147483649"));
  REQUIRE(Rejects<int16_t>("32768"));
  REQUIRE(Rejects<int16_t>("-32769"));
  REQUIRE(Rejects<int8_t>("128"));
  REQUIRE(Rejects<int8_t>("-129"));
}

TEST_CASE("a signed decimal integer rejects whitespace and trailing text",
          "[pgwire_numeric_text]") {
  REQUIRE(Rejects<int64_t>(""));
  REQUIRE(Rejects<int64_t>(" 12"));
  REQUIRE(Rejects<int64_t>("12 "));
  REQUIRE(Rejects<int64_t>("\t-12\n"));
  REQUIRE(Rejects<int64_t>("12abc"));
  REQUIRE(Rejects<int64_t>("1.0"));
  REQUIRE(Rejects<int64_t>("0x10"));
  REQUIRE(Rejects<int64_t>("-"));
  REQUIRE(Rejects<int64_t>("+"));
  REQUIRE(Rejects<int64_t>("--1"));
}

TEST_CASE("a failed parse leaves the caller's value untouched", "[pgwire_numeric_text]") {
  int64_t value = 41;
  REQUIRE_FALSE(ParseDecimalInteger("12abc", value));
  REQUIRE((value == 41));
  REQUIRE_FALSE(ParseDecimalInteger("9223372036854775808", value));
  REQUIRE((value == 41));
  REQUIRE_FALSE(ParseDecimalInteger("", value));
  REQUIRE((value == 41));

  uint64_t unsigned_value = 41;
  REQUIRE_FALSE(ParseDecimalInteger("-1", unsigned_value));
  REQUIRE((unsigned_value == 41));
}

TEST_CASE("a decimal real reads every character and nothing else", "[pgwire_numeric_text]") {
  REQUIRE(ParsesSecondsTo("0", 0.0));
  REQUIRE(ParsesSecondsTo("0.002", 0.002));
  REQUIRE(ParsesSecondsTo("12.5", 12.5));
  REQUIRE(ParsesSecondsTo("-1.25", -1.25));
  REQUIRE(ParsesSecondsTo("1e-6", 1e-6));

  double parsed = 7.0;
  REQUIRE_FALSE(ParseDecimalReal("", parsed));
  REQUIRE((parsed == 7.0));
  REQUIRE_FALSE(ParseDecimalReal("0.002us", parsed));
  REQUIRE((parsed == 7.0));
  REQUIRE_FALSE(ParseDecimalReal("1.0s", parsed));
  REQUIRE((parsed == 7.0));
  REQUIRE_FALSE(ParseDecimalReal("abc", parsed));
  REQUIRE((parsed == 7.0));
  REQUIRE_FALSE(ParseDecimalReal("12abc", parsed));
  REQUIRE((parsed == 7.0));
}
