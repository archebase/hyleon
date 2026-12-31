#include "duckdb.hpp"
#include "hyleon/storage/dataset/dataset_cache.hpp"
#include "hyleon/storage/index/column_stats.hpp"
#include "hyleon/testing/lance_column_stats_probe.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::storage {}
using namespace hyleon::storage;
using namespace hyleon::storage;
using namespace ::hyleon::testing;

namespace {

TEST_CASE("the column statistics cache initializes under concurrent first use",
          "[session_cache_assertions]") {
  ::hyleon::testing::DrainColumnStatsCache();
  constexpr int kWorkers = 8;
  std::atomic<int> ready{0};
  std::atomic<int> finished{0};
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);
  for (int worker = 0; worker < kWorkers; worker++) {
    workers.emplace_back([&, worker]() {
      const auto uri = "s3://bucket/column_stats_concurrent_" + std::to_string(worker) + ".lance";
      ready.fetch_add(1);
      while (ready.load() < kWorkers) {
      }
      hyleon::storage::LanceTableStats stats;
      stats.emplace_back();
      stats.front().distinct_count = worker;
      hyleon::storage::StoreLanceColumnStats(uri, 1, {"id"}, stats);
      const auto cached = hyleon::storage::LookupLanceColumnStats(
          hyleon::storage::LanceColumnStatsKey(uri, 1));
      if (cached == nullptr || cached->stats.size() != 1 ||
          cached->stats.front().distinct_count != worker) {
        failures.fetch_add(1);
      }
      finished.fetch_add(1);
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  REQUIRE((failures.load() == 0));
  REQUIRE((finished.load() == kWorkers));
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == static_cast<std::size_t>(kWorkers)));
  for (int worker = 0; worker < kWorkers; worker++) {
    const auto uri = "s3://bucket/column_stats_concurrent_" + std::to_string(worker) + ".lance";
    REQUIRE((hyleon::storage::LookupLanceColumnStats(
                 hyleon::storage::LanceColumnStatsKey(uri, 1)) != nullptr));
  }
  for (int worker = 0; worker < kWorkers; worker++) {
    hyleon::storage::LanceInvalidateColumnStatsForPath(
        "s3://bucket/column_stats_concurrent_" + std::to_string(worker) + ".lance");
  }
  ::hyleon::testing::DrainColumnStatsCache();
}

TEST_CASE("the column statistics cache evicts the oldest entry at its capacity",
          "[session_cache_assertions]") {
  const std::size_t overflow = 1100;
  const std::size_t capacity = ::hyleon::testing::ColumnStatsCacheCapacity();
  const std::size_t total = capacity + overflow;
  const auto uri_at = [](std::size_t index) {
    return "s3://bucket/column_stats_eviction_" + std::to_string(index) + ".lance";
  };
  for (std::size_t index = 0; index < total; index++) {
    hyleon::storage::LanceTableStats stats;
    stats.emplace_back();
    stats.front().distinct_count = static_cast<int64_t>(index);
    hyleon::storage::StoreLanceColumnStats(uri_at(index), 1, {"id"}, stats);
  }
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == capacity));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(uri_at(overflow - 1),
                                                                          1)) == nullptr));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(uri_at(overflow), 1)) !=
           nullptr));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(uri_at(total - 1), 1)) !=
           nullptr));
  for (std::size_t index = overflow; index < total; index++) {
    hyleon::storage::LanceInvalidateColumnStatsForPath(uri_at(index));
  }
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == 0));
}

TEST_CASE("storing column statistics again for one version replaces the cached entry",
          "[session_cache_assertions]") {
  const std::string uri = "s3://bucket/column_stats_replace.lance";
  hyleon::storage::LanceTableStats initial;
  initial.emplace_back();
  initial.front().distinct_count = 2;
  hyleon::storage::StoreLanceColumnStats(uri, 11, {"id"}, initial);

  const auto key = hyleon::storage::LanceColumnStatsKey(uri, 11);
  auto stored = hyleon::storage::LookupLanceColumnStats(key);
  REQUIRE((stored != nullptr));
  REQUIRE((stored->stats.size() == 1));
  REQUIRE((stored->stats.front().distinct_count == 2));
  const auto entries = ::hyleon::testing::ColumnStatsCacheEntryCount();
  REQUIRE((entries >= 1));

  hyleon::storage::LanceTableStats updated;
  updated.emplace_back();
  updated.front().distinct_count = 5;
  updated.front().min_value = "1";
  updated.front().max_value = "9";
  hyleon::storage::StoreLanceColumnStats(uri, 11, {"id", "label"}, updated);

  auto replaced = hyleon::storage::LookupLanceColumnStats(key);
  REQUIRE((replaced != nullptr));
  REQUIRE((replaced->column_names == std::vector<std::string>{"id", "label"}));
  REQUIRE((replaced->stats.size() == 1));
  REQUIRE((replaced->stats.front().distinct_count == 5));
  REQUIRE((replaced->stats.front().min_value == "1"));
  REQUIRE((replaced->stats.front().max_value == "9"));
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == entries));

  hyleon::storage::LanceInvalidateColumnStatsForPath(uri);
  REQUIRE((hyleon::storage::LookupLanceColumnStats(key) == nullptr));
}

TEST_CASE("column statistics accept an empty column set", "[session_cache_assertions]") {
  const std::string uri;
  hyleon::storage::StoreLanceColumnStats(uri, 0, {}, {});
  const auto key = hyleon::storage::LanceColumnStatsKey(uri, 0);
  auto cached = hyleon::storage::LookupLanceColumnStats(key);
  REQUIRE((cached != nullptr));
  REQUIRE((cached->column_names.empty()));
  REQUIRE((cached->stats.empty()));
  hyleon::storage::LanceInvalidateColumnStatsForPath(uri);
  REQUIRE((hyleon::storage::LookupLanceColumnStats(key) == nullptr));
}

TEST_CASE("Lance path dataset cache keys fingerprint the storage options they were built from",
          "[session_cache_assertions]") {
  const std::string path = "s3://bucket/dataset.lance";
  const duckdb::vector<duckdb::string> keys{"region", "endpoint"};
  const duckdb::vector<duckdb::string> values{"us-east-1", "https://storage.example"};

  const duckdb::vector<duckdb::string> no_options;
  const auto plain = hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
      path, no_options, no_options);
  REQUIRE((plain.rfind("path|", 0) == 0));
  REQUIRE((plain == hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
                        path, no_options, no_options)));
  REQUIRE((plain != hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
                        "other.lance", no_options, no_options)));

  const auto optioned =
      hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(path, keys,
                                                                                     values);
  REQUIRE((optioned != plain));
  REQUIRE(
      (optioned == hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
                       path, keys, values)));

  const duckdb::vector<duckdb::string> reordered_values{"https://storage.example", "us-east-1"};
  REQUIRE((hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
               path, keys, reordered_values) != optioned));
  const duckdb::vector<duckdb::string> first_value{values[0]};
  const duckdb::vector<duckdb::string> first_key{keys[0]};
  REQUIRE((hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
               path, first_key, first_value) != optioned));
}

TEST_CASE("a Lance path dataset cache key rejects mismatched storage option lists",
          "[session_cache_assertions]") {
  const duckdb::vector<duckdb::string> keys{"region"};
  const duckdb::vector<duckdb::string> values{"us-east-1"};
  const duckdb::vector<duckdb::string> no_options;
  REQUIRE_THROWS_AS(hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
                        "s3://bucket/x.lance", keys, no_options),
                    duckdb::InternalException);
  REQUIRE_THROWS_AS(hyleon::storage::LanceBuildResolvedPathDatasetCacheKey(
                        "s3://bucket/x.lance", no_options, values),
                    duckdb::InternalException);
}

TEST_CASE("Lance namespace dataset cache keys bind credentials by fingerprint",
          "[session_cache_assertions]") {
  hyleon::storage::LanceNamespaceDatasetCacheKeyInput input;
  input.endpoint = "https://catalog.example";
  input.table_id = "analytics/events";
  input.bearer_token = "bearer-secret";
  input.api_key = "api-secret";
  input.delimiter = "~";
  input.headers_tsv = "x-api-key\tsecret-header";

  const auto key =
      hyleon::storage::LanceBuildNamespaceDatasetCacheKey(input);
  REQUIRE((key.rfind("namespace|", 0) == 0));
  REQUIRE(
      (key == hyleon::storage::LanceBuildNamespaceDatasetCacheKey(input)));
  REQUIRE((key.find("catalog.example") != std::string::npos));
  REQUIRE((key.find("analytics/events") != std::string::npos));
  REQUIRE((key.find("bearer-secret") == std::string::npos));
  REQUIRE((key.find("api-secret") == std::string::npos));
  REQUIRE((key.find("secret-header") == std::string::npos));

  auto other_token = input;
  other_token.bearer_token = "other-bearer";
  REQUIRE((hyleon::storage::LanceBuildNamespaceDatasetCacheKey(
               other_token) != key));

  auto other_key = input;
  other_key.api_key = "other-api";
  REQUIRE((hyleon::storage::LanceBuildNamespaceDatasetCacheKey(other_key) !=
           key));

  auto empty_headers = input;
  empty_headers.headers_tsv.clear();
  REQUIRE((hyleon::storage::LanceBuildNamespaceDatasetCacheKey(
               empty_headers) != key));

  auto other_delimiter = input;
  other_delimiter.delimiter = "|";
  REQUIRE((hyleon::storage::LanceBuildNamespaceDatasetCacheKey(
               other_delimiter) != key));

  auto other_table = input;
  other_table.table_id = "analytics/other";
  REQUIRE((hyleon::storage::LanceBuildNamespaceDatasetCacheKey(
               other_table) != key));
}

TEST_CASE("column statistics round trip through the value types the cache stores",
          "[session_cache_assertions]") {
  hyleon::storage::LanceTableStats stats;
  hyleon::storage::LanceColumnStats first;
  first.null_count = 1;
  first.distinct_count = 2;
  first.min_value = "a";
  first.max_value = "z";
  stats.push_back(first);
  hyleon::storage::LanceTableStats copied = stats;
  REQUIRE((copied.size() == 1));
  REQUIRE((copied.front().min_value == "a"));
  hyleon::storage::LanceTableStats const moved = std::move(copied);
  REQUIRE((moved.size() == 1));
  const std::string uri = "s3://bucket/column_stats_round_trip.lance";
  hyleon::storage::StoreLanceColumnStats(uri, 5, {"id", "label"}, moved);
  const auto cached = hyleon::storage::LookupLanceColumnStats(
      hyleon::storage::LanceColumnStatsKey(uri, 5));
  REQUIRE((cached != nullptr));
  REQUIRE((cached->stats.front().max_value == "z"));
  hyleon::storage::LanceInvalidateColumnStatsForPath(uri);
}

}
