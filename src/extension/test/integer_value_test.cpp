#include "catch.hpp"

#include "duckdb/hyleon/extension/integer_value.hpp"

#include <cstdint>
#include <limits>
#include <optional>
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;

namespace {

using duckdb::Value;

}

TEST_CASE("TryReadIntegerValue reads every integer width as int64", "[integer_value]") {
  REQUIRE((TryReadIntegerValue(Value::TINYINT(-8)) == std::optional<int64_t>(-8)));
  REQUIRE((TryReadIntegerValue(Value::SMALLINT(300)) == std::optional<int64_t>(300)));
  REQUIRE((TryReadIntegerValue(Value::INTEGER(-70000)) == std::optional<int64_t>(-70000)));
  REQUIRE((TryReadIntegerValue(Value::BIGINT(std::numeric_limits<int64_t>::max())) ==
           std::optional<int64_t>(std::numeric_limits<int64_t>::max())));
  REQUIRE((TryReadIntegerValue(Value::UTINYINT(200)) == std::optional<int64_t>(200)));
  REQUIRE((TryReadIntegerValue(Value::USMALLINT(60000)) == std::optional<int64_t>(60000)));
  REQUIRE(
      (TryReadIntegerValue(Value::UINTEGER(4000000000U)) == std::optional<int64_t>(4000000000LL)));
  REQUIRE(
      (TryReadIntegerValue(Value::UBIGINT(9000000000ULL)) == std::optional<int64_t>(9000000000LL)));
}

TEST_CASE("TryReadIntegerValue refuses values outside the integer widths", "[integer_value]") {
  REQUIRE_FALSE(TryReadIntegerValue(
                    Value::UBIGINT(static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1U))
                    .has_value());
  REQUIRE_FALSE(TryReadIntegerValue(Value(double(1.5))).has_value());
  REQUIRE_FALSE(TryReadIntegerValue(Value("12")).has_value());
  REQUIRE_FALSE(TryReadIntegerValue(Value::BOOLEAN(true)).has_value());
  REQUIRE_FALSE(TryReadIntegerValue(Value(nullptr)).has_value());
}

TEST_CASE("TryReadUnsignedIntegerValue reads every unsigned width as uint64", "[integer_value]") {
  REQUIRE((TryReadUnsignedIntegerValue(Value::UTINYINT(255)) == std::optional<uint64_t>(255)));
  REQUIRE((TryReadUnsignedIntegerValue(Value::USMALLINT(65535)) == std::optional<uint64_t>(65535)));
  REQUIRE((TryReadUnsignedIntegerValue(Value::UINTEGER(4000000000U)) ==
           std::optional<uint64_t>(4000000000ULL)));
  REQUIRE((TryReadUnsignedIntegerValue(Value::UBIGINT(std::numeric_limits<uint64_t>::max())) ==
           std::optional<uint64_t>(std::numeric_limits<uint64_t>::max())));
  REQUIRE((TryReadUnsignedIntegerValue(Value::TINYINT(127)) == std::optional<uint64_t>(127)));
  REQUIRE((TryReadUnsignedIntegerValue(Value::BIGINT(std::numeric_limits<int64_t>::max())) ==
           std::optional<uint64_t>(std::numeric_limits<int64_t>::max())));
}

TEST_CASE("TryReadUnsignedIntegerValue refuses negative and non-integer values",
          "[integer_value]") {
  REQUIRE_FALSE(TryReadUnsignedIntegerValue(Value::TINYINT(-1)).has_value());
  REQUIRE_FALSE(TryReadUnsignedIntegerValue(Value::BIGINT(-1)).has_value());
  REQUIRE_FALSE(TryReadUnsignedIntegerValue(Value(double(1.5))).has_value());
  REQUIRE_FALSE(TryReadUnsignedIntegerValue(Value("12")).has_value());
  REQUIRE_FALSE(TryReadUnsignedIntegerValue(Value::BOOLEAN(true)).has_value());
  REQUIRE_FALSE(TryReadUnsignedIntegerValue(Value(nullptr)).has_value());
}
