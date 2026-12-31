#pragma once

#include <cstddef>
#include <list>
#include <string>
#include <unordered_map>

namespace hyleon::storage {
using namespace ::duckdb;

struct CacheEvictionLimits {
  std::size_t max_count = 0;
  std::size_t max_bytes = 0;
  std::size_t held_bytes = 0;
  std::size_t count = 0;
};

std::size_t CacheEvictionCount(const CacheEvictionLimits& limits);

template <typename ENTRY, typename BYTES_OF>
std::size_t EvictCacheEntriesFromFront(std::unordered_map<std::string, ENTRY>& entries,
                                       std::list<std::string>& order,
                                       const CacheEvictionLimits& limits, BYTES_OF bytes_of) {
  CacheEvictionLimits effective = limits;
  effective.count = order.size();
  effective.held_bytes = 0;
  for (const auto& key : order) {
    effective.held_bytes += bytes_of(entries.at(key));
  }
  const std::size_t evicted = CacheEvictionCount(effective);
  for (std::size_t index = 0; index < evicted; index++) {
    const auto entry = entries.find(order.front());
    if (entry != entries.end()) {
      entries.erase(entry);
    }
    order.pop_front();
  }
  return evicted;
}

}
