#pragma once

#include <cstddef>
#include <mutex>

#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
using namespace duckdb::hyleon::storage::lance;

namespace hyleon::testing {

inline std::size_t ColumnStatsCacheCapacity() {
  return kLanceColumnStatsMaxEntries;
}

inline std::size_t ColumnStatsCacheEntryCount() {
  auto& state = LanceColumnStatsCache();
  const std::lock_guard<std::mutex> guard(state.mutex);
  return state.entries.size();
}

inline void DrainColumnStatsCache() {
  auto& state = LanceColumnStatsCache();
  const std::lock_guard<std::mutex> guard(state.mutex);
  state.entries.clear();
  state.entry_order.clear();
}

inline std::size_t ColumnStatsInvalidationCapacity() {
  auto& state = LanceColumnStatsCache();
  const std::lock_guard<std::mutex> guard(state.mutex);
  return state.generations.Capacity();
}

inline std::size_t ColumnStatsInvalidationCount() {
  auto& state = LanceColumnStatsCache();
  const std::lock_guard<std::mutex> guard(state.mutex);
  return state.generations.Size();
}

}
