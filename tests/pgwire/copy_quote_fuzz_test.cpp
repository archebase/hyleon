#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "catch.hpp"
#include "sql_escapes.hpp"

namespace {

using ::hyleon::pgwire::AppendCopyQuotedField;

std::string ReferenceQuoteField(std::string_view value) {
  std::string quoted(1, '"');
  for (const char ch : value) {
    quoted.push_back(ch);
    if (ch == '"') {
      quoted.push_back('"');
    }
  }
  quoted.push_back('"');
  return quoted;
}

std::string Quotes(size_t count) {
  const std::string quotes(count, '"');
  return quotes;
}

std::string CopyQuotedField(std::string_view value) {
  std::string out;
  AppendCopyQuotedField(value, out);
  return out;
}

class SplitMix64 {
public:
  explicit SplitMix64(uint64_t seed) : state_(seed) {}

  uint64_t Next() {
    state_ += 0x9E3779B97F4A7C15ULL;
    uint64_t z = state_;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  size_t Below(size_t bound) {
    return bound == 0 ? 0 : static_cast<size_t>(Next() % bound);
  }

  char Pick(std::string_view alphabet) {
    return alphabet[Below(alphabet.size())];
  }

private:
  uint64_t state_;
};

std::string RandomValue(SplitMix64& rng) {
  static constexpr std::string_view kAlphabet =
      "\"\"\"\"\\\\\t\n\r ,();'EeXuU0189abcABz\x00\x01\x7f\xff";
  static constexpr std::string_view kQuotes = "\"";
  const size_t kind = rng.Below(8);
  switch (kind) {
    case 0:
      return {};
    case 1: {
      const size_t length = 4096 + rng.Below(65536);
      std::string value;
      value.reserve(length);
      for (size_t i = 0; i < length; i++) {
        value.push_back(rng.Pick(kAlphabet));
      }
      return value;
    }
    case 2: {
      const size_t length = 1 + rng.Below(32);
      std::string value(1, '"');
      for (size_t i = 0; i < length; i++) {
        value.push_back(rng.Pick(kQuotes));
      }
      if (rng.Below(2) == 0) {
        value.push_back('"');
      }
      return value;
    }
    case 3: {
      const size_t length = rng.Below(40);
      std::string value(1, '"');
      for (size_t i = 0; i < length; i++) {
        value.push_back(rng.Pick(kAlphabet));
      }
      return value;
    }
    default: {
      const size_t length = rng.Below(64);
      std::string value;
      value.reserve(length);
      for (size_t i = 0; i < length; i++) {
        value.push_back(rng.Pick(kAlphabet));
      }
      return value;
    }
  }
}

}

TEST_CASE("the copy field quoting matches raw CSV field quoting byte for byte",
          "[pgwire_identifiers]") {
  const uint64_t cases = 200000;
  SplitMix64 rng(0x5EED1234ULL);
  size_t mismatches = 0;
  for (uint64_t i = 0; i < cases; i++) {
    const std::string value = RandomValue(rng);
    const std::string expected = ReferenceQuoteField(value);
    const std::string actual = CopyQuotedField(value);
    if (expected != actual) {
      if (mismatches == 0) {
        static_cast<void>(
            std::fprintf(stderr, "copy field quoting mismatch, value size %zu\n", value.size()));
      }
      mismatches++;
    }
  }
  static_cast<void>(std::fprintf(stderr, "copy field quoting fuzz: %llu cases, %zu mismatches\n",
                                 static_cast<unsigned long long>(cases), mismatches));
  REQUIRE((mismatches == 0));
}

TEST_CASE("the copy field quoting wraps raw values and doubles every inner quote",
          "[pgwire_identifiers]") {
  REQUIRE((CopyQuotedField("") == "\"\""));
  REQUIRE((CopyQuotedField("plain") == "\"plain\""));
  REQUIRE((CopyQuotedField("a\"b") == "\"a\"\"b\""));
  REQUIRE((CopyQuotedField("\"plain\"") == "\"\"\"plain\"\"\""));
  REQUIRE((CopyQuotedField("\"a\"\"b\"") == "\"\"\"a\"\"\"\"b\"\"\""));
  REQUIRE((CopyQuotedField("\"\"") == Quotes(6)));
  REQUIRE((CopyQuotedField(Quotes(0)) == Quotes(2)));
  REQUIRE((CopyQuotedField(Quotes(1)) == Quotes(4)));
  REQUIRE((CopyQuotedField(Quotes(2)) == Quotes(6)));
  REQUIRE((CopyQuotedField(Quotes(3)) == Quotes(8)));
  REQUIRE((CopyQuotedField(Quotes(4)) == Quotes(10)));
  REQUIRE((CopyQuotedField(Quotes(5)) == Quotes(12)));
  REQUIRE((CopyQuotedField(Quotes(6)) == Quotes(14)));
  REQUIRE((CopyQuotedField("\"unterminated") == "\"\"\"unterminated\""));
  REQUIRE((CopyQuotedField("a\"") == "\"a\"\"\""));
  REQUIRE((CopyQuotedField("a\"b\"c") == "\"a\"\"b\"\"c\""));
  REQUIRE((CopyQuotedField("\t\n\\") == "\"\t\n\\\""));
}
