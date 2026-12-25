#include <string>

#include "catch.hpp"
#include "pgwire/identifier_char.hpp"

namespace {

using hyleon::pgwire::IsIdentifierByte;
using hyleon::pgwire::IsIdentifierChar;
using hyleon::pgwire::IsIdentifierStart;

std::string IdentifierBytes() {
  return "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789$";
}

std::string NotIdentifierBytes() {
  return " .-/\"'`;:?!@#%^&*+=|\\~(){}[],<>\t\n\r\xE4\xB8\xAD\xC4";
}

}

TEST_CASE("the identifier byte set is the ASCII letters, the digits, '_' and '$'",
          "[pgwire_identifier_char][tokens]") {
  for (const char byte : IdentifierBytes()) {
    INFO(byte);
    REQUIRE(IsIdentifierChar(byte));
    REQUIRE_FALSE(IsIdentifierByte(byte));
    const bool start = byte != '$' && (byte < '0' || byte > '9');
    REQUIRE((IsIdentifierStart(byte) == start));
  }
  for (const char byte : NotIdentifierBytes()) {
    INFO(byte);
    REQUIRE_FALSE(IsIdentifierChar(byte));
    REQUIRE_FALSE(IsIdentifierStart(byte));
    REQUIRE(IsIdentifierByte(byte));
  }
}

TEST_CASE("the three identifier predicates agree on every byte",
          "[pgwire_identifier_char][tokens]") {
  for (int value = 0; value <= 0xFF; value++) {
    const auto byte = static_cast<char>(static_cast<unsigned char>(value));
    INFO(value);
    REQUIRE((IsIdentifierByte(byte) == !IsIdentifierChar(byte)));
    REQUIRE((IsIdentifierChar(byte) || !IsIdentifierStart(byte)));
    REQUIRE((IsIdentifierChar(byte) ==
             (IsIdentifierStart(byte) || (byte >= '0' && byte <= '9') || byte == '$')));
  }
}
