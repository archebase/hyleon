#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "../../../src/storage/catalog/detail/display_internal.hpp"
#include "catch.hpp"

namespace {

using ::hyleon::storage::DatasetVersionNumber;
using ::hyleon::storage::TransactionReadVersion;
using ::hyleon::storage::TransactionStillActive;

}

TEST_CASE("a transaction entry name carries the read version its file was named with",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens]") {
  REQUIRE((TransactionReadVersion("7-6c1a4c4e-2b16-4b5e-9c4e-1b4a6f0e9d22.txn") ==
           std::optional<uint64_t>(7)));
  REQUIRE((TransactionReadVersion("0-1.txn") == std::optional<uint64_t>(0)));

  SECTION("names without a read version prefix are not transaction files") {
    REQUIRE_FALSE(TransactionReadVersion("").has_value());
    REQUIRE_FALSE(TransactionReadVersion(".txn").has_value());
    REQUIRE_FALSE(TransactionReadVersion("-7.txn").has_value());
    REQUIRE_FALSE(TransactionReadVersion("-").has_value());
    REQUIRE_FALSE(TransactionReadVersion("abc-7.txn").has_value());
    REQUIRE_FALSE(TransactionReadVersion("7abc-9.txn").has_value());
    REQUIRE_FALSE(TransactionReadVersion("7.txn").has_value());
    REQUIRE_FALSE(TransactionReadVersion(" 7-x.txn").has_value());
  }

  SECTION("a read version beyond the 64-bit range is not parsed") {
    REQUIRE_FALSE(TransactionReadVersion("18446744073709551616-x.txn").has_value());
    REQUIRE((TransactionReadVersion("18446744073709551615-x.txn") ==
             std::optional<uint64_t>(std::numeric_limits<uint64_t>::max())));
  }
}

TEST_CASE("a transaction at the read version 64-bit maximum stays active for a later dataset",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens]") {
  constexpr auto kMaximum = std::numeric_limits<uint64_t>::max();
  REQUIRE(TransactionStillActive(kMaximum, 2));
  REQUIRE(TransactionStillActive(kMaximum - 1, 2));
  REQUIRE(TransactionStillActive(0, 1));
  REQUIRE(TransactionStillActive(1, 2));
  REQUIRE(TransactionStillActive(0, 0));
  REQUIRE_FALSE(TransactionStillActive(0, 2));
  REQUIRE_FALSE(TransactionStillActive(4, 6));
  REQUIRE(TransactionStillActive(5, 6));
}

TEST_CASE("a dataset version reads only the decimal text after its last colon",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens]") {
  REQUIRE((DatasetVersionNumber("lance-version:000000000012") == std::optional<uint64_t>(12)));
  REQUIRE((DatasetVersionNumber("snapshot:a:7") == std::optional<uint64_t>(7)));
  REQUIRE((DatasetVersionNumber(":0") == std::optional<uint64_t>(0)));
  REQUIRE((DatasetVersionNumber("lance-version:18446744073709551615") ==
           std::optional<uint64_t>(std::numeric_limits<uint64_t>::max())));

  SECTION("text without a colon or without only digits after it is not a version") {
    REQUIRE_FALSE(DatasetVersionNumber("").has_value());
    REQUIRE_FALSE(DatasetVersionNumber("lance-version").has_value());
    REQUIRE_FALSE(DatasetVersionNumber("lance-version:").has_value());
    REQUIRE_FALSE(DatasetVersionNumber("lance-version:12abc").has_value());
    REQUIRE_FALSE(DatasetVersionNumber("lance-version:-12").has_value());
    REQUIRE_FALSE(DatasetVersionNumber("lance-version: 12").has_value());
  }

  SECTION("a version beyond the 64-bit range is not parsed") {
    REQUIRE_FALSE(DatasetVersionNumber("lance-version:18446744073709551616").has_value());
  }
}
