#include "catch.hpp"

#include <ctime>
#include <deque>
#include <limits>

#include "duckdb/hyleon/functions/mcap/mcap_cache_expiry.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;

namespace {

struct Entry {
  int value = 0;
  std::time_t used = 0;
};

std::deque<Entry> EntriesAt(const std::deque<std::time_t>& used) {
  std::deque<Entry> entries;
  for (const auto stamp : used) {
    entries.push_back(Entry{static_cast<int>(entries.size()), stamp});
  }
  return entries;
}

}

TEST_CASE("expired entries leave from the front and fresh ones stay", "[mcap_cache_expiry]") {
  auto entries = EntriesAt({100, 110, 140});
  EvictExpiredCacheEntriesFromFront(entries, 200, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE((entries.size() == 1));
  REQUIRE((entries.front().used == 140));
  REQUIRE((entries.front().value == 2));
}

TEST_CASE("an entry exactly at the age limit stays", "[mcap_cache_expiry]") {
  auto entries = EntriesAt({139, 140});
  EvictExpiredCacheEntriesFromFront(entries, 200, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE((entries.size() == 1));
  REQUIRE((entries.front().used == 140));
}

TEST_CASE("every expired entry leaves, leaving the deque empty", "[mcap_cache_expiry]") {
  auto entries = EntriesAt({10, 20, 30});
  EvictExpiredCacheEntriesFromFront(entries, 200, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE(entries.empty());
  EvictExpiredCacheEntriesFromFront(entries, 200, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE(entries.empty());
}

TEST_CASE("the age sweep never subtracts two timestamps into overflow", "[mcap_cache_expiry]") {
  const std::time_t lowest = std::numeric_limits<std::time_t>::min();
  const std::time_t highest = std::numeric_limits<std::time_t>::max();
  auto expired = EntriesAt({lowest});
  EvictExpiredCacheEntriesFromFront(expired, highest, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE(expired.empty());
  auto fresh = EntriesAt({highest});
  EvictExpiredCacheEntriesFromFront(fresh, lowest, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE((fresh.size() == 1));
  REQUIRE((fresh.front().used == highest));
}

TEST_CASE("a cache entry never reads older when the clock lags it", "[mcap_cache_expiry]") {
  auto entries = EntriesAt({200});
  EvictExpiredCacheEntriesFromFront(entries, 140, 60,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE((entries.size() == 1));
  REQUIRE((entries.front().used == 200));
}

TEST_CASE("a negative age stays fresh and a negative limit expires", "[mcap_cache_expiry]") {
  auto entries = EntriesAt({40});
  EvictExpiredCacheEntriesFromFront(entries, 0, 60, [](const Entry& entry) { return entry.used; });
  REQUIRE((entries.size() == 1));
  EvictExpiredCacheEntriesFromFront(entries, 100, -1,
                                    [](const Entry& entry) { return entry.used; });
  REQUIRE(entries.empty());
}
