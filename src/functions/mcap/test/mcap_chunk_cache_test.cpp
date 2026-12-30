#include "catch.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_function_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/object_cache_generation.hpp"

#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::ScratchPath;

std::string ChunkedEpisode() {
  return ::hyleon::testing::ChunkedVideoContainerBytes(false).bytes;
}

}

TEST_CASE("the cache keeps no more entries than its ceiling", "[mcap_chunk_cache]") {
  auto& cache = duckdb::hyleon::functions::mcap::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  cache.Clear();
  const auto ceiling = duckdb::hyleon::functions::mcap::ChunkCache::kMaxEntries;
  const auto too_many = ceiling + duckdb::hyleon::functions::mcap::ChunkCache::kMaxEntries;
  for (std::size_t index = 0; index < too_many; index++) {
    duckdb::hyleon::storage::lance::LanceObjectLocation location;
    location.uri = "/tmp/hyleon_mcap_cache_ceiling_" + std::to_string(index) + ".mcap";
    duckdb::hyleon::functions::mcap::InvalidateMcapObjectCaches(location);
    WriteBytes(location.uri, "0123456789abcdef");
    REQUIRE((cache.ReadChunk(location, 0, 16)->size() == 16));
  }
  const auto held = cache.Size();
  cache.SetLimit(0);
  INFO("entries held after " << too_many << " reads: " << held);
  REQUIRE((held == ceiling));
}

TEST_CASE("chunks read by one run register one entry per range", "[mcap_chunk_cache]") {
  const ScratchPath path("/tmp/hyleon_mcap_cache_one_entry_per_run.mcap");
  WriteBytes(path, ChunkedEpisode());
  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;
  const auto first = duckdb::hyleon::functions::mcap::OpenEpisodeSummary(location)->chunks.front();
  const ScratchPath merged("/tmp/hyleon_mcap_cache_one_entry_per_run_merged.mcap");
  WriteBytes(merged, std::string(first.chunk_length + first.chunk_length, 'm'));
  duckdb::hyleon::storage::lance::LanceObjectLocation merged_location;
  merged_location.uri = merged;

  auto& cache = duckdb::hyleon::functions::mcap::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  cache.Clear();
  const auto chunk_bytes = cache.ReadChunk(location, first.chunk_start_offset, first.chunk_length);
  const auto after_chunk = cache.Size();
  REQUIRE((chunk_bytes->size() == first.chunk_length));
  const auto merged_bytes = cache.ReadChunk(merged_location, 0, first.chunk_length * 2);
  const auto after_merged = cache.Size();
  cache.SetLimit(0);
  INFO("entries after one run: " << after_chunk << ", after the merged window: " << after_merged);
  REQUIRE((after_chunk == 1));
  REQUIRE((merged_bytes->size() == first.chunk_length * 2));
  REQUIRE((after_merged == 2));
}

TEST_CASE("an entry past the byte budget goes, the budgeted ones stay", "[mcap_chunk_cache]") {
  auto& cache = duckdb::hyleon::functions::mcap::ChunkCache::Get();
  cache.SetLimit(64);
  cache.Clear();
  const auto budget = cache.Budget();
  const ScratchPath first_path("/tmp/hyleon_mcap_cache_oversized_first.mcap");
  const ScratchPath second_path("/tmp/hyleon_mcap_cache_oversized_second.mcap");
  WriteBytes(first_path, "abcd");
  WriteBytes(second_path, "efgh");
  duckdb::hyleon::storage::lance::LanceObjectLocation first;
  first.uri = first_path;
  duckdb::hyleon::storage::lance::LanceObjectLocation second;
  second.uri = second_path;
  REQUIRE((cache.ReadChunk(first, 0, 4)->size() == 4));
  REQUIRE((cache.ReadChunk(second, 0, 4)->size() == 4));
  const auto before = cache.Size();

  const ScratchPath big_path("/tmp/hyleon_mcap_cache_oversized_big.mcap");
  WriteBytes(big_path, std::string(4096, 'x'));
  duckdb::hyleon::storage::lance::LanceObjectLocation big;
  big.uri = big_path;
  const auto bytes = cache.ReadChunk(big, 0, 4096);
  const auto after = cache.Size();
  const auto held = cache.HeldBytes();
  const auto kept = *cache.ReadChunk(first, 0, 4);
  const auto held_after = cache.HeldBytes();
  cache.SetLimit(0);
  INFO("entries before the oversized read: " << before << ", after: " << after
                                             << ", bytes held: " << held);
  REQUIRE((bytes->size() == 4096));
  REQUIRE((after <= before));
  REQUIRE((held <= budget));
  REQUIRE((held_after <= budget));
  REQUIRE((kept == "abcd"));
}

TEST_CASE("a smaller budget leaves nothing over it, the last entry included",
          "[mcap_chunk_cache]") {
  auto& cache = duckdb::hyleon::functions::mcap::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  cache.Clear();
  const ScratchPath path("/tmp/hyleon_mcap_cache_shrink.mcap");
  WriteBytes(path, std::string(8192, 'y'));
  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;
  REQUIRE((cache.ReadChunk(location, 0, 8192)->size() == 8192));
  REQUIRE((cache.HeldBytes() > 0));

  cache.SetLimit(64);
  const auto held = cache.HeldBytes();
  const auto size = cache.Size();
  cache.SetLimit(0);
  INFO("bytes held after the budget shrank below one entry: " << held << ", entries: " << size);
  REQUIRE((held == 0));
  REQUIRE((size == 0));
}

TEST_CASE("a hit moves its entry out of the way of the age sweep", "[mcap_chunk_cache]") {
  const ScratchPath older("/tmp/hyleon_mcap_cache_age_older.mcap");
  const ScratchPath newer("/tmp/hyleon_mcap_cache_age_newer.mcap");
  WriteBytes(older, "older-0lder-0lder");
  WriteBytes(newer, "newer-newer-newer");
  duckdb::hyleon::storage::lance::LanceObjectLocation older_location;
  older_location.uri = older;
  duckdb::hyleon::storage::lance::LanceObjectLocation newer_location;
  newer_location.uri = newer;

  auto& cache = duckdb::hyleon::functions::mcap::ChunkCache::Get();
  cache.SetLimit(1ULL << 20U);
  cache.Clear();
  cache.Expire(std::time(nullptr));
  REQUIRE((*cache.ReadChunk(older_location, 0, 16) == "older-0lder-0lde"));
  REQUIRE((*cache.ReadChunk(newer_location, 0, 16) == "newer-newer-newe"));
  const auto both_held = cache.Size();
  cache.Expire(std::time(nullptr) + 120);
  const auto after_sweep = cache.Size();
  REQUIRE((*cache.ReadChunk(older_location, 0, 16) == "older-0lder-0lde"));
  const auto older_back = cache.Size();
  REQUIRE((*cache.ReadChunk(newer_location, 0, 16) == "newer-newer-newe"));
  const auto newer_back = cache.Size();
  cache.Expire(std::time(nullptr) + 120);
  const auto swept = cache.Size();
  cache.SetLimit(0);
  INFO("held: " << both_held << ", swept: " << after_sweep << ", older back: " << older_back
                << ", newer back: " << newer_back << ", final sweep: " << swept);
  REQUIRE((both_held == 2));
  REQUIRE((after_sweep == 0));
  REQUIRE((older_back == 1));
  REQUIRE((newer_back == 2));
  REQUIRE((swept == 0));
}

TEST_CASE("a generation move to the back of the table keeps the oldest identity's slot",
          "[mcap_chunk_cache]") {
  duckdb::hyleon::storage::ObjectCacheGenerationTable table(3);
  table.Invalidate("a");
  table.Invalidate("b");
  table.Invalidate("c");
  auto stamp = [&table](const std::string& key) { return table.Read(key); };
  REQUIRE((stamp("a").generation == 1));
  REQUIRE((stamp("a").epoch == 0));

  table.Invalidate("a");
  REQUIRE((stamp("a").generation == 2));
  REQUIRE((stamp("b").generation == 1));

  table.Invalidate("d");
  INFO("b generation after d: " << stamp("b").generation << ", epoch: " << stamp("b").epoch);
  REQUIRE((stamp("b").generation == 0));
  REQUIRE((stamp("b").epoch == 1));
  REQUIRE((stamp("c").generation == 1));
  REQUIRE((stamp("a").generation == 2));
  REQUIRE((stamp("d").generation == 1));
  REQUIRE((table.Size() == 3));
}

TEST_CASE("a generation read racing an invalidation never sees a torn stamp",
          "[mcap_chunk_cache]") {
  duckdb::hyleon::storage::ObjectCacheGenerationTable table(64);
  for (int index = 0; index < 64; index++) {
    table.Invalidate("key-" + std::to_string(index));
  }
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> reads{0};
  std::atomic<uint64_t> torn{0};
  std::atomic<uint64_t> oversized{0};
  std::thread reader([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      const auto stamp = table.Read("key-7");
      if (stamp.generation > 1) {
        torn.fetch_add(1, std::memory_order_relaxed);
      }
      reads.fetch_add(1, std::memory_order_relaxed);
    }
  });
  std::thread sizer([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      if (table.Size() > table.Capacity()) {
        oversized.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  for (int index = 0; index < 2000; index++) {
    table.Invalidate("hot-" + std::to_string(index % 32));
  }
  stop.store(true, std::memory_order_relaxed);
  reader.join();
  sizer.join();
  INFO("reads: " << reads.load() << ", torn stamps: " << torn.load()
                 << ", oversized sizes: " << oversized.load());
  REQUIRE((reads.load() > 0));
  REQUIRE((torn.load() == 0));
  REQUIRE((oversized.load() == 0));
  REQUIRE((table.Size() <= table.Capacity()));
}

#if defined(__linux__)
TEST_CASE("invalidations past the table capacity do not retain every snapshot",
          "[mcap_chunk_cache]") {
  const auto resident_kib = []() -> int64_t {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
      if (line.starts_with("VmRSS:")) {
        return std::stoll(line.substr(6));
      }
    }
    return -1;
  };

  constexpr std::size_t kCapacity = 4096;
  auto table = std::make_unique<duckdb::hyleon::storage::ObjectCacheGenerationTable>(kCapacity);
  for (std::size_t index = 0; index < kCapacity; index++) {
    table->Invalidate("key-" + std::to_string(index));
  }
  const int64_t before = resident_kib();
  for (int index = 0; index < 4000; index++) {
    table->Invalidate("hot-" + std::to_string(index % 64));
  }
  const int64_t after = resident_kib();
  constexpr int64_t kMaxGrowthKib = int64_t{256} * 1024;
  INFO("resident before: " << before << " kB, after: " << after << " kB");
  REQUIRE((before > 0));
  REQUIRE((after - before < kMaxGrowthKib));
}
#endif
