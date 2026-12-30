#include "hyleon/common/text/hex.hpp"

#include <string>
#include <string_view>

#include "catch.hpp"
using namespace ::hyleon::common;
using namespace ::hyleon::common::text;

namespace {

using ::hyleon::common::text::AppendByteaHex;
using ::hyleon::common::text::AppendHexByte;
using ::hyleon::common::text::AppendHexEscapedByte;
using ::hyleon::common::text::ByteaHex;
using ::hyleon::common::text::DecodeHex;
using ::hyleon::common::text::HexDigitChar;
using ::hyleon::common::text::HexDigitValue;
using ::hyleon::common::text::IsHexDigit;

TEST_CASE("hex encoding produces the bytea text form", "[pgwire_hex]") {
  REQUIRE((ByteaHex("") == "\\x"));
  REQUIRE((ByteaHex(std::string("\x00\x1f\xff", 3)) == "\\x001fff"));
  REQUIRE((HexDigitChar(0x0A) == 'a'));
  REQUIRE((HexDigitChar(0x0F) == 'f'));

  std::string nibbles = "pre";
  AppendHexByte(nibbles, 0xAB);
  REQUIRE((nibbles == "preab"));

  std::string escaped;
  AppendHexEscapedByte(escaped, 0x0F);
  REQUIRE((escaped == "\\x0f"));

  std::string appended = "x";
  AppendByteaHex(appended, std::string("\xde\xad", 2));
  REQUIRE((appended == "x\\xdead"));
}

TEST_CASE("hex decoding round-trips and rejects malformed input", "[pgwire_hex]") {
  std::string bytes;
  REQUIRE(DecodeHex("001fFF", bytes));
  REQUIRE((bytes == std::string("\x00\x1f\xff", 3)));

  std::string odd;
  REQUIRE_FALSE(DecodeHex("abc", odd));
  REQUIRE(odd.empty());

  std::string invalid;
  REQUIRE_FALSE(DecodeHex("00zz", invalid));

  std::string empty;
  REQUIRE(DecodeHex("", empty));
  REQUIRE(empty.empty());
}

TEST_CASE("hex digit classification matches the encoding table", "[pgwire_hex]") {
  REQUIRE(IsHexDigit('0'));
  REQUIRE(IsHexDigit('9'));
  REQUIRE(IsHexDigit('a'));
  REQUIRE(IsHexDigit('F'));
  REQUIRE_FALSE(IsHexDigit('g'));
  REQUIRE_FALSE(IsHexDigit('-'));
  REQUIRE((HexDigitValue('0') == 0));
  REQUIRE((HexDigitValue('9') == 9));
  REQUIRE((HexDigitValue('a') == 10));
  REQUIRE((HexDigitValue('F') == 15));
  REQUIRE((HexDigitValue('g') == -1));
}

}
