#include "duckdb.hpp"
#include "lance_column_stats.hpp"
#include "lance_column_stats_probe.hpp"
#include "lance_dataset_cache.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

TEST_CASE("the column statistics cache initializes under concurrent first use",
          "[session_cache_assertions]") {
  duckdb::lance_test_probe::DrainColumnStatsCache();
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
      duckdb::LanceTableStats stats;
      stats.emplace_back();
      stats.front().distinct_count = worker;
      duckdb::StoreLanceColumnStats(uri, 1, {"id"}, stats);
      const auto cached = duckdb::LookupLanceColumnStats(duckdb::LanceColumnStatsKey(uri, 1));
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
  REQUIRE((duckdb::lance_test_probe::ColumnStatsCacheEntryCount() ==
           static_cast<std::size_t>(kWorkers)));
  for (int worker = 0; worker < kWorkers; worker++) {
    const auto uri = "s3://bucket/column_stats_concurrent_" + std::to_string(worker) + ".lance";
    REQUIRE((duckdb::LookupLanceColumnStats(duckdb::LanceColumnStatsKey(uri, 1)) != nullptr));
  }
  for (int worker = 0; worker < kWorkers; worker++) {
    duckdb::LanceInvalidateColumnStatsForPath("s3://bucket/column_stats_concurrent_" +
                                              std::to_string(worker) + ".lance");
  }
  duckdb::lance_test_probe::DrainColumnStatsCache();
}

TEST_CASE("the column statistics cache evicts the oldest entry at its capacity",
          "[session_cache_assertions]") {
  const std::size_t overflow = 1100;
  const std::size_t capacity = duckdb::lance_test_probe::ColumnStatsCacheCapacity();
  const std::size_t total = capacity + overflow;
  const auto uri_at = [](std::size_t index) {
    return "s3://bucket/column_stats_eviction_" + std::to_string(index) + ".lance";
  };
  for (std::size_t index = 0; index < total; index++) {
    duckdb::LanceTableStats stats;
    stats.emplace_back();
    stats.front().distinct_count = static_cast<int64_t>(index);
    duckdb::StoreLanceColumnStats(uri_at(index), 1, {"id"}, stats);
  }
  REQUIRE((duckdb::lance_test_probe::ColumnStatsCacheEntryCount() == capacity));
  REQUIRE((duckdb::LookupLanceColumnStats(duckdb::LanceColumnStatsKey(uri_at(overflow - 1), 1)) ==
           nullptr));
  REQUIRE((duckdb::LookupLanceColumnStats(duckdb::LanceColumnStatsKey(uri_at(overflow), 1)) !=
           nullptr));
  REQUIRE((duckdb::LookupLanceColumnStats(duckdb::LanceColumnStatsKey(uri_at(total - 1), 1)) !=
           nullptr));
  for (std::size_t index = overflow; index < total; index++) {
    duckdb::LanceInvalidateColumnStatsForPath(uri_at(index));
  }
  REQUIRE((duckdb::lance_test_probe::ColumnStatsCacheEntryCount() == 0));
}

TEST_CASE("storing column statistics again for one version replaces the cached entry",
          "[session_cache_assertions]") {
  const std::string uri = "s3://bucket/column_stats_replace.lance";
  duckdb::LanceTableStats initial;
  initial.emplace_back();
  initial.front().distinct_count = 2;
  duckdb::StoreLanceColumnStats(uri, 11, {"id"}, initial);

  const auto key = duckdb::LanceColumnStatsKey(uri, 11);
  auto stored = duckdb::LookupLanceColumnStats(key);
  REQUIRE((stored != nullptr));
  REQUIRE((stored->stats.size() == 1));
  REQUIRE((stored->stats.front().distinct_count == 2));
  const auto entries = duckdb::lance_test_probe::ColumnStatsCacheEntryCount();
  REQUIRE((entries >= 1));

  duckdb::LanceTableStats updated;
  updated.emplace_back();
  updated.front().distinct_count = 5;
  updated.front().min_value = "1";
  updated.front().max_value = "9";
  duckdb::StoreLanceColumnStats(uri, 11, {"id", "label"}, updated);

  auto replaced = duckdb::LookupLanceColumnStats(key);
  REQUIRE((replaced != nullptr));
  REQUIRE((replaced->column_names == std::vector<std::string>{"id", "label"}));
  REQUIRE((replaced->stats.size() == 1));
  REQUIRE((replaced->stats.front().distinct_count == 5));
  REQUIRE((replaced->stats.front().min_value == "1"));
  REQUIRE((replaced->stats.front().max_value == "9"));
  REQUIRE((duckdb::lance_test_probe::ColumnStatsCacheEntryCount() == entries));

  duckdb::LanceInvalidateColumnStatsForPath(uri);
  REQUIRE((duckdb::LookupLanceColumnStats(key) == nullptr));
}

TEST_CASE("column statistics accept an empty column set", "[session_cache_assertions]") {
  const std::string uri;
  duckdb::StoreLanceColumnStats(uri, 0, {}, {});
  const auto key = duckdb::LanceColumnStatsKey(uri, 0);
  auto cached = duckdb::LookupLanceColumnStats(key);
  REQUIRE((cached != nullptr));
  REQUIRE((cached->column_names.empty()));
  REQUIRE((cached->stats.empty()));
  duckdb::LanceInvalidateColumnStatsForPath(uri);
  REQUIRE((duckdb::LookupLanceColumnStats(key) == nullptr));
}

TEST_CASE("Lance path dataset cache keys fingerprint the storage options they were built from",
          "[session_cache_assertions]") {
  const std::string path = "s3://bucket/dataset.lance";
  const duckdb::vector<duckdb::string> keys{"region", "endpoint"};
  const duckdb::vector<duckdb::string> values{"us-east-1", "https://storage.example"};

  const duckdb::vector<duckdb::string> no_options;
  const auto plain = duckdb::LanceBuildResolvedPathDatasetCacheKey(path, no_options, no_options);
  REQUIRE((plain.rfind("path|", 0) == 0));
  REQUIRE((plain == duckdb::LanceBuildResolvedPathDatasetCacheKey(path, no_options, no_options)));
  REQUIRE((plain !=
           duckdb::LanceBuildResolvedPathDatasetCacheKey("other.lance", no_options, no_options)));

  const auto optioned = duckdb::LanceBuildResolvedPathDatasetCacheKey(path, keys, values);
  REQUIRE((optioned != plain));
  REQUIRE((optioned == duckdb::LanceBuildResolvedPathDatasetCacheKey(path, keys, values)));

  const duckdb::vector<duckdb::string> reordered_values{"https://storage.example", "us-east-1"};
  REQUIRE(
      (duckdb::LanceBuildResolvedPathDatasetCacheKey(path, keys, reordered_values) != optioned));
  const duckdb::vector<duckdb::string> first_value{values[0]};
  const duckdb::vector<duckdb::string> first_key{keys[0]};
  REQUIRE(
      (duckdb::LanceBuildResolvedPathDatasetCacheKey(path, first_key, first_value) != optioned));
}

TEST_CASE("a Lance path dataset cache key rejects mismatched storage option lists",
          "[session_cache_assertions]") {
  const duckdb::vector<duckdb::string> keys{"region"};
  const duckdb::vector<duckdb::string> values{"us-east-1"};
  const duckdb::vector<duckdb::string> no_options;
  REQUIRE_THROWS_AS(
      duckdb::LanceBuildResolvedPathDatasetCacheKey("s3://bucket/x.lance", keys, no_options),
      duckdb::InternalException);
  REQUIRE_THROWS_AS(
      duckdb::LanceBuildResolvedPathDatasetCacheKey("s3://bucket/x.lance", no_options, values),
      duckdb::InternalException);
}

TEST_CASE("Lance namespace dataset cache keys bind credentials by fingerprint",
          "[session_cache_assertions]") {
  duckdb::LanceNamespaceDatasetCacheKeyInput input;
  input.endpoint = "https://catalog.example";
  input.table_id = "analytics/events";
  input.bearer_token = "bearer-secret";
  input.api_key = "api-secret";
  input.delimiter = "~";
  input.headers_tsv = "x-api-key\tsecret-header";

  const auto key = duckdb::LanceBuildNamespaceDatasetCacheKey(input);
  REQUIRE((key.rfind("namespace|", 0) == 0));
  REQUIRE((key == duckdb::LanceBuildNamespaceDatasetCacheKey(input)));
  REQUIRE((key.find("catalog.example") != std::string::npos));
  REQUIRE((key.find("analytics/events") != std::string::npos));
  REQUIRE((key.find("bearer-secret") == std::string::npos));
  REQUIRE((key.find("api-secret") == std::string::npos));
  REQUIRE((key.find("secret-header") == std::string::npos));

  auto other_token = input;
  other_token.bearer_token = "other-bearer";
  REQUIRE((duckdb::LanceBuildNamespaceDatasetCacheKey(other_token) != key));

  auto other_key = input;
  other_key.api_key = "other-api";
  REQUIRE((duckdb::LanceBuildNamespaceDatasetCacheKey(other_key) != key));

  auto empty_headers = input;
  empty_headers.headers_tsv.clear();
  REQUIRE((duckdb::LanceBuildNamespaceDatasetCacheKey(empty_headers) != key));

  auto other_delimiter = input;
  other_delimiter.delimiter = "|";
  REQUIRE((duckdb::LanceBuildNamespaceDatasetCacheKey(other_delimiter) != key));

  auto other_table = input;
  other_table.table_id = "analytics/other";
  REQUIRE((duckdb::LanceBuildNamespaceDatasetCacheKey(other_table) != key));
}

TEST_CASE("column statistics round trip through the value types the cache stores",
          "[session_cache_assertions]") {
  duckdb::LanceTableStats stats;
  duckdb::LanceColumnStats first;
  first.null_count = 1;
  first.distinct_count = 2;
  first.min_value = "a";
  first.max_value = "z";
  stats.push_back(first);
  duckdb::LanceTableStats copied = stats;
  REQUIRE((copied.size() == 1));
  REQUIRE((copied.front().min_value == "a"));
  duckdb::LanceTableStats const moved = std::move(copied);
  REQUIRE((moved.size() == 1));
  const std::string uri = "s3://bucket/column_stats_round_trip.lance";
  duckdb::StoreLanceColumnStats(uri, 5, {"id", "label"}, moved);
  const auto cached = duckdb::LookupLanceColumnStats(duckdb::LanceColumnStatsKey(uri, 5));
  REQUIRE((cached != nullptr));
  REQUIRE((cached->stats.front().max_value == "z"));
  duckdb::LanceInvalidateColumnStatsForPath(uri);
}

}
