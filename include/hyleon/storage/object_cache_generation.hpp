#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>

#include "hyleon/storage/cache_eviction.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

inline constexpr std::size_t kUnboundedBytes = std::numeric_limits<std::size_t>::max();

struct ObjectCacheStamp {
  uint64_t generation = 0;
  uint64_t epoch = 0;
};

class ObjectCacheGenerationTable {
public:
  explicit ObjectCacheGenerationTable(std::size_t capacity) : capacity_(capacity) {}

  ~ObjectCacheGenerationTable() = default;

  ObjectCacheGenerationTable(const ObjectCacheGenerationTable&) = delete;
  ObjectCacheGenerationTable& operator=(const ObjectCacheGenerationTable&) = delete;
  ObjectCacheGenerationTable(ObjectCacheGenerationTable&&) = delete;
  ObjectCacheGenerationTable& operator=(ObjectCacheGenerationTable&&) = delete;

  [[nodiscard]] ObjectCacheStamp Read(const std::string& key) const {
    const std::lock_guard<std::mutex> guard(mutex_);
    ObjectCacheStamp stamp;
    stamp.epoch = epoch_;
    const auto entry = generations_.find(key);
    if (entry != generations_.end()) {
      stamp.generation = entry->second;
    }
    return stamp;
  }

  void Invalidate(const std::string& key) {
    const std::lock_guard<std::mutex> guard(mutex_);
    auto existing = generations_.find(key);
    if (existing != generations_.end()) {
      existing->second++;
      auto position = position_of_.at(key);
      order_.splice(order_.end(), order_, position);
      position_of_[key] = std::prev(order_.end());
    } else {
      generations_.emplace(key, 1);
      order_.push_back(key);
      position_of_.emplace(key, std::prev(order_.end()));
    }
    while (order_.size() > capacity_) {
      const auto& oldest = order_.front();
      generations_.erase(oldest);
      position_of_.erase(oldest);
      order_.pop_front();
      epoch_++;
    }
  }

  [[nodiscard]] std::size_t Size() const {
    const std::lock_guard<std::mutex> guard(mutex_);
    return generations_.size();
  }

  [[nodiscard]] std::size_t Capacity() const {
    return capacity_;
  }

private:
  std::size_t capacity_;
  mutable std::mutex mutex_;
  uint64_t epoch_ = 0;
  std::unordered_map<std::string, uint64_t> generations_;
  std::list<std::string> order_;
  std::unordered_map<std::string, std::list<std::string>::iterator> position_of_;
};

}
