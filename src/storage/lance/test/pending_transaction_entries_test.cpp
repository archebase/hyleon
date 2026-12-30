#include "catch.hpp"

#include "duckdb/hyleon/storage/lance/transaction/pending_transaction_entries.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
using namespace duckdb::hyleon::storage::lance;

namespace {

using duckdb::transaction_t;
using ::duckdb::hyleon::storage::lance::transaction::PendingTransactionEntries;

struct Entry {
  int64_t schema_id = 0;
  std::string name;
  int* payload = nullptr;
};

using Entries = PendingTransactionEntries<Entry>;

std::size_t VisitedCount(const Entries& entries, transaction_t txid) {
  return entries.Visit(txid, [](const std::vector<Entry>& visited) { return visited.size(); });
}

}

TEST_CASE("pending transaction entries stay per transaction", "[pending_transaction_entries]") {
  Entries entries;
  int first = 1;
  int second = 2;
  entries.Record(10, Entry{1, "users", &first});
  entries.Record(20, Entry{1, "events", &second});

  const auto is_name = [](const std::string& name) {
    return [&name](const Entry& entry) { return entry.name == name; };
  };
  REQUIRE(entries.AnyOf(10, is_name("users")));
  REQUIRE_FALSE(entries.AnyOf(10, is_name("events")));
  REQUIRE(entries.AnyOf(20, is_name("events")));
  REQUIRE_FALSE(entries.AnyOf(30, is_name("users")));
  REQUIRE((VisitedCount(entries, 10) == 1));
  REQUIRE((VisitedCount(entries, 30) == 0));
}

TEST_CASE("pending transaction entries visit only the named transaction",
          "[pending_transaction_entries]") {
  Entries entries;
  int first = 1;
  int second = 2;
  entries.Record(10, Entry{1, "users", &first});
  entries.Record(20, Entry{1, "events", &second});

  const auto name = entries.Visit(10, [](const std::vector<Entry>& visited) {
    return visited.empty() ? std::string() : visited.front().name;
  });
  REQUIRE((name == "users"));
}

TEST_CASE("pending transaction entries find the entry a predicate selects",
          "[pending_transaction_entries]") {
  Entries entries;
  int first = 1;
  int second = 2;
  entries.Record(10, Entry{1, "users", &first});
  entries.Record(10, Entry{2, "users", &second});

  auto* const find = entries.Visit(10, [](const std::vector<Entry>& visited) -> int* {
    for (const auto& entry : visited) {
      if (entry.schema_id == 2 && entry.name == "users") {
        return entry.payload;
      }
    }
    return nullptr;
  });
  REQUIRE((find == &second));
}

TEST_CASE("pending transaction entries hand out the transaction entries once",
          "[pending_transaction_entries]") {
  Entries entries;
  int first = 1;
  entries.Record(10, Entry{1, "users", &first});
  entries.Record(10, Entry{2, "events", &first});
  entries.Record(20, Entry{1, "orders", &first});

  const auto taken = entries.Take(10);
  REQUIRE((taken.size() == 2));
  REQUIRE((taken[0].name == "users"));
  REQUIRE((taken[1].name == "events"));
  REQUIRE((entries.Take(10).empty()));
  REQUIRE((VisitedCount(entries, 10) == 0));
  REQUIRE((entries.Take(20).size() == 1));
}

TEST_CASE("pending transaction entries drop one transaction without touching the others",
          "[pending_transaction_entries]") {
  Entries entries;
  int first = 1;
  entries.Record(10, Entry{1, "users", &first});
  entries.Record(20, Entry{1, "events", &first});

  entries.Clear(10);
  const auto is_users = [](const Entry& entry) { return entry.name == "users"; };
  REQUIRE_FALSE(entries.AnyOf(10, is_users));
  REQUIRE((VisitedCount(entries, 20) == 1));
  entries.Clear(30);
  REQUIRE((entries.Take(20).size() == 1));
}
