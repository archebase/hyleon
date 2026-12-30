#include "duckdb/hyleon/storage/lance/dataset/http_byte_count.hpp"

#include <cstdint>
#include <limits>
#include <string>

#include "catch.hpp"
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance;

namespace {

using ::duckdb::hyleon::storage::lance::dataset::TryParseHttpByteCount;

bool ParsesByteCount(const std::string& text, uint64_t& out) {
  out = 41;
  return TryParseHttpByteCount(text, out);
}

}

TEST_CASE("an HTTP byte count reads every digit of the header value", "[http_byte_count]") {
  uint64_t parsed = 0;
  REQUIRE(ParsesByteCount("0", parsed));
  REQUIRE((parsed == 0));
  REQUIRE(ParsesByteCount("000", parsed));
  REQUIRE((parsed == 0));
  REQUIRE(ParsesByteCount("1024", parsed));
  REQUIRE((parsed == 1024));
  REQUIRE(ParsesByteCount("9223372036854775807", parsed));
  REQUIRE((parsed == 9223372036854775807ULL));
}

TEST_CASE("an HTTP byte count accepts the uint64 upper bound and refuses one past it",
          "[http_byte_count]") {
  uint64_t parsed = 0;
  REQUIRE(ParsesByteCount("18446744073709551615", parsed));
  REQUIRE((parsed == std::numeric_limits<uint64_t>::max()));

  REQUIRE_FALSE(ParsesByteCount("18446744073709551616", parsed));
  REQUIRE_FALSE(ParsesByteCount("99999999999999999999999", parsed));
}

TEST_CASE("an HTTP byte count refuses anything that is not a bare run of digits",
          "[http_byte_count]") {
  uint64_t parsed = 0;
  REQUIRE_FALSE(ParsesByteCount("", parsed));
  REQUIRE_FALSE(ParsesByteCount("+1", parsed));
  REQUIRE_FALSE(ParsesByteCount("-1", parsed));
  REQUIRE_FALSE(ParsesByteCount(" 1", parsed));
  REQUIRE_FALSE(ParsesByteCount("1 ", parsed));
  REQUIRE_FALSE(ParsesByteCount("1,024", parsed));
  REQUIRE_FALSE(ParsesByteCount("1024;", parsed));
  REQUIRE_FALSE(ParsesByteCount("0x10", parsed));
}
