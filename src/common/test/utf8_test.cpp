#include "catch.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/text/utf8.hpp"
using namespace ::hyleon::common;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::text;

namespace {

using ::hyleon::common::text::AppendUtf8CodePoint;
using ::hyleon::common::text::ReadUtf8CodePoint;
using ::hyleon::common::text::Utf8CodePoint;
using ::hyleon::common::text::Utf8Status;

std::string Encode(uint32_t code_point) {
  std::string out;
  REQUIRE(AppendUtf8CodePoint(code_point, out));
  return out;
}

Utf8CodePoint Decode(std::string_view text, size_t& offset) {
  Utf8CodePoint decoded;
  REQUIRE((ReadUtf8CodePoint(text, offset, decoded) == Utf8Status::Ok));
  return decoded;
}

}

TEST_CASE("a code point round-trips through the UTF-8 encoder and decoder", "[utf8_codec]") {
  const std::vector<std::pair<uint32_t, std::string>> rows = {
      {0x00, "00"},          {0x41, "41"},          {0x7F, "7f"},
      {0x80, "c280"},        {0xE9, "c3a9"},        {0x7FF, "dfbf"},
      {0x800, "e0a080"},     {0x65E5, "e697a5"},    {0xFFFF, "efbfbf"},
      {0x10000, "f0908080"}, {0x1F600, "f09f9880"}, {kMaxUtf8CodePoint, "f48fbfbf"},
  };
  for (const auto& [code_point, expected_hex] : rows) {
    INFO(code_point);
    const std::string encoded = Encode(code_point);
    std::string hex;
    for (const char byte : encoded) {
      const auto value = static_cast<uint8_t>(byte);
      static constexpr std::string_view kDigits = "0123456789abcdef";
      hex.push_back(kDigits[value >> 4U]);
      hex.push_back(kDigits[value & 0x0FU]);
    }
    REQUIRE((hex == expected_hex));
    size_t offset = 0;
    const auto decoded = Decode(encoded, offset);
    REQUIRE((decoded.code_point == code_point));
    REQUIRE((decoded.length == encoded.size()));
    REQUIRE((offset == encoded.size()));
  }
}

TEST_CASE("the UTF-8 encoder refuses a code point past the last one", "[utf8_codec]") {
  std::string out;
  REQUIRE_FALSE(AppendUtf8CodePoint(kMaxUtf8CodePoint + 1U, out));
  REQUIRE(out.empty());
  REQUIRE_FALSE(AppendUtf8CodePoint(0xFFFFFFFFU, out));
  REQUIRE(out.empty());
}

TEST_CASE("the UTF-8 decoder reports the lead byte it cannot use", "[utf8_codec]") {
  const std::vector<std::string> malformed = {
      "\x80", "\xBF", "\xF8", "\xFF", "\xFE",
  };
  for (const auto& text : malformed) {
    INFO(static_cast<int>(static_cast<uint8_t>(text[0])));
    size_t offset = 0;
    Utf8CodePoint decoded;
    REQUIRE((ReadUtf8CodePoint(text, offset, decoded) == Utf8Status::MalformedLead));
    REQUIRE((offset == 0));
  }
}

TEST_CASE("the UTF-8 decoder reports a sequence that stops early", "[utf8_codec]") {
  const std::vector<std::string> truncated = {
      "\xC3",
      "\xE6\x97",
      "\xF0\x9F\x98",
      "\xC3\xA9\xE6\x97",
  };
  const std::vector<size_t> expected_offsets = {0, 0, 0, 2};
  for (size_t index = 0; index < truncated.size(); index++) {
    INFO(index);
    size_t offset = expected_offsets[index];
    Utf8CodePoint decoded;
    REQUIRE((ReadUtf8CodePoint(truncated[index], offset, decoded) == Utf8Status::Truncated));
    REQUIRE((offset == expected_offsets[index]));
  }
}

TEST_CASE("a string decodes into its code points in order", "[utf8_codec]") {
  const std::string text = "a\xC3\xA9\xE6\x97\xA5\xF0\x9F\x98\x80";
  const std::vector<uint32_t> expected = {0x61, 0xE9, 0x65E5, 0x1F600};
  std::vector<uint32_t> decoded;
  size_t offset = 0;
  while (offset < text.size()) {
    decoded.push_back(Decode(text, offset).code_point);
  }
  REQUIRE((decoded == expected));
  REQUIRE((offset == text.size()));
  std::string reencoded;
  for (const uint32_t code_point : decoded) {
    REQUIRE(AppendUtf8CodePoint(code_point, reencoded));
  }
  REQUIRE((reencoded == text));
}

TEST_CASE("the UTF-32 writer emits the bytes the decoder sees", "[utf8_codec]") {
  const std::string text = "hello";
  std::string expected;
  for (size_t offset = 0; offset < text.size();) {
    const auto decoded = Decode(text, offset);
    REQUIRE((decoded.code_point == static_cast<uint32_t>(text[offset - 1])));
    ::hyleon::common::bytes::WriteU32(expected, decoded.code_point);
  }
  REQUIRE((expected ==
           std::string("\x68\x00\x00\x00\x65\x00\x00\x00\x6c\x00\x00\x00\x6c\x00\x00\x00\x6f\x00"
                       "\x00\x00",
                       20)));
}
