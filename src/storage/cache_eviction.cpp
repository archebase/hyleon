#include "hyleon/storage/cache_eviction.hpp"
#include <cstddef>

using namespace ::duckdb;
namespace hyleon::storage {

std::size_t CacheEvictionCount(const CacheEvictionLimits& limits) {
  std::size_t evicted = 0;
  while (evicted < limits.count) {
    const bool over_count = limits.count - evicted > limits.max_count;
    const bool over_bytes = limits.held_bytes > limits.max_bytes;
    if (!over_count && !over_bytes) {
      break;
    }
    evicted++;
  }
  return evicted;
}

}
