#pragma once

#include <cstdint>
#include <ctime>

namespace hyleon::sql {
using namespace ::duckdb;

inline bool CacheEntryExpired(std::time_t now, std::time_t used, std::time_t max_age_seconds) {
  if (max_age_seconds < 0) {
    return now >= used;
  }
  if (now >= used) {
    return static_cast<uint64_t>(now) - static_cast<uint64_t>(used) >
           static_cast<uint64_t>(max_age_seconds);
  }
  return false;
}

template <typename ENTRIES, typename USED_OF>
void EvictExpiredCacheEntriesFromFront(ENTRIES& entries, std::time_t now,
                                       std::time_t max_age_seconds, USED_OF used_of) {
  while (!entries.empty() && CacheEntryExpired(now, used_of(entries.front()), max_age_seconds)) {
    entries.pop_front();
  }
}

}
