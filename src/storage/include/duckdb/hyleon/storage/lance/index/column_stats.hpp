#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/hyleon/storage/object_cache_generation.hpp"
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;

namespace duckdb::hyleon::storage::lance::index {

struct LanceColumnStats {
  int64_t null_count = 0;
  int64_t distinct_count = 0;
  std::string min_value;
  std::string max_value;
};

using LanceTableStats = std::vector<LanceColumnStats>;

struct LanceCachedColumnStats {
  std::vector<std::string> column_names;
  LanceTableStats stats;
};

using LanceCachedColumnStatsPtr = std::shared_ptr<const LanceCachedColumnStats>;

inline constexpr std::size_t kLanceColumnStatsMaxEntries = 256;
inline constexpr std::size_t kLanceColumnStatsMaxInvalidations = 1024;

struct LanceColumnStatsEntry {
  std::string dataset_uri;
  LanceCachedColumnStatsPtr stats;
  std::list<std::string>::iterator order;
};

struct LanceColumnStatsCacheState {
  std::mutex mutex;
  std::unordered_map<std::string, LanceColumnStatsEntry> entries;
  std::list<std::string> entry_order;
  duckdb::hyleon::storage::ObjectCacheGenerationTable generations{
      kLanceColumnStatsMaxInvalidations};
};

inline LanceColumnStatsCacheState& LanceColumnStatsCache() {
  static LanceColumnStatsCacheState state;
  return state;
}

inline std::string LanceColumnStatsKeyForStamp(
    const std::string& dataset_uri, int64_t version,
    const duckdb::hyleon::storage::ObjectCacheStamp& stamp) {
  return dataset_uri + "#" + std::to_string(version) + "#" + std::to_string(stamp.generation) +
         "#" + std::to_string(stamp.epoch);
}

inline std::string LanceColumnStatsKey(const std::string& dataset_uri, int64_t version) {
  const auto stamp = LanceColumnStatsCache().generations.Read(dataset_uri);
  return LanceColumnStatsKeyForStamp(dataset_uri, version, stamp);
}

inline void StoreLanceColumnStats(const std::string& dataset_uri, int64_t version,
                                  std::vector<std::string> column_names, LanceTableStats stats) {
  auto entry = std::make_shared<const LanceCachedColumnStats>(
      LanceCachedColumnStats{std::move(column_names), std::move(stats)});
  auto& state = LanceColumnStatsCache();
  const auto stamp = state.generations.Read(dataset_uri);
  const auto key = LanceColumnStatsKeyForStamp(dataset_uri, version, stamp);
  const std::lock_guard<std::mutex> guard(state.mutex);
  auto existing = state.entries.find(key);
  if (existing != state.entries.end()) {
    existing->second.stats = std::move(entry);
    state.entry_order.splice(state.entry_order.end(), state.entry_order, existing->second.order);
    return;
  }
  duckdb::hyleon::storage::EvictCacheEntriesFromFront(
      state.entries, state.entry_order,
      {kLanceColumnStatsMaxEntries - 1, duckdb::hyleon::storage::kUnboundedBytes},
      [](const LanceColumnStatsEntry&) { return std::size_t{0}; });
  state.entry_order.push_back(key);
  auto order = std::prev(state.entry_order.end());
  state.entries.emplace(key, LanceColumnStatsEntry{dataset_uri, std::move(entry), order});
}

inline LanceCachedColumnStatsPtr LookupLanceColumnStats(const std::string& key) {
  auto& state = LanceColumnStatsCache();
  const std::lock_guard<std::mutex> guard(state.mutex);
  auto entry = state.entries.find(key);
  if (entry == state.entries.end()) {
    return nullptr;
  }
  state.entry_order.splice(state.entry_order.end(), state.entry_order, entry->second.order);
  return entry->second.stats;
}

inline void LanceInvalidateColumnStatsForPath(const std::string& dataset_uri) {
  auto& state = LanceColumnStatsCache();
  const std::lock_guard<std::mutex> guard(state.mutex);
  state.generations.Invalidate(dataset_uri);
  for (auto entry = state.entries.begin(); entry != state.entries.end();) {
    if (entry->second.dataset_uri != dataset_uri) {
      entry++;
      continue;
    }
    state.entry_order.erase(entry->second.order);
    entry = state.entries.erase(entry);
  }
}

}
