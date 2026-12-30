#include "hyleon/common/text/base64.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "catch.hpp"
using namespace ::hyleon::common;
using namespace ::hyleon::common::text;

namespace {

using ::hyleon::common::text::Base64Decode;
using ::hyleon::common::text::Base64Encode;

TEST_CASE("base64 encoding pads the standard alphabet", "[pgwire_base64]") {
  REQUIRE(Base64Encode(std::string_view("")).empty());
  REQUIRE((Base64Encode(std::string_view("f")) == "Zg=="));
  REQUIRE((Base64Encode(std::string_view("fo")) == "Zm8="));
  REQUIRE((Base64Encode(std::string_view("foo")) == "Zm9v"));
  REQUIRE((Base64Encode(std::string_view("foob")) == "Zm9vYg=="));
  REQUIRE((Base64Encode(std::string_view("fooba")) == "Zm9vYmE="));
  REQUIRE((Base64Encode(std::string_view("foobar")) == "Zm9vYmFy"));

  const std::vector<uint8_t> bytes = {0xCA, 0xFE};
  REQUIRE((Base64Encode(bytes) == "yv4="));
}

TEST_CASE("base64 decoding round-trips and rejects malformed input", "[pgwire_base64]") {
  for (const std::string_view text : {"", "f", "fo", "foo", "foob", "fooba", "foobar"}) {
    std::string decoded;
    REQUIRE(Base64Decode(Base64Encode(text), decoded));
    REQUIRE((decoded == text));
  }

  std::string unpadded;
  REQUIRE(Base64Decode("Zm9vYg", unpadded));
  REQUIRE((unpadded == "foob"));

  for (const std::string_view malformed : {"Z", "Zm9v=", "Zm9v=====", "Z=9v", "Zm9v!", "===="}) {
    std::string untouched = "sentinel";
    REQUIRE_FALSE(Base64Decode(malformed, untouched));
    REQUIRE((untouched == "sentinel"));
  }
}

}
