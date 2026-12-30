#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>

#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/object_cache_generation.hpp"
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

uint64_t McapObjectCacheGeneration(const std::string& identity);

ObjectCacheStamp McapObjectCacheStamp(const std::string& identity);

void InvalidateMcapObjectCaches(const LanceObjectLocation& location);

std::size_t McapObjectCacheGenerationCapacity();

std::size_t McapObjectCacheGenerationCount();

class ChunkCache {
public:
  static constexpr uint64_t kMinBytes = 256ULL * 1024ULL * 1024ULL;
  static constexpr uint64_t kMaxBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
  static constexpr std::size_t kMaxEntries = 256;

  static ChunkCache& Get();

  void SetLimit(uint64_t bytes);

  [[nodiscard]] size_t Budget() const;

  [[nodiscard]] size_t Size() const;

  [[nodiscard]] size_t HeldBytes() const;

  std::shared_ptr<const std::string> ReadWhole(const LanceObjectLocation& location);

  std::shared_ptr<const std::string> Read(const LanceObjectLocation& location, uint64_t offset,
                                          uint64_t length);

  std::shared_ptr<const std::string> ReadChunk(const LanceObjectLocation& location, uint64_t offset,
                                               uint64_t length);

  void Expire(std::time_t now);

  void Clear();

private:
  struct Entry {
    std::string key;
    std::string identity;
    uint64_t generation = 0;
    uint64_t epoch = 0;
    uint64_t offset = 0;
    uint64_t length = 0;
    std::shared_ptr<const std::string> bytes;
    std::time_t used = 0;
    std::size_t held = 0;
  };

  static constexpr std::time_t kMaxAgeSeconds = 60;

  size_t HeldBytesLocked() const;
  size_t BudgetLocked() const;
  void EvictExpiredLocked(std::time_t now);
  void TrimLocked();
  void StoreLocked(Entry entry, std::time_t now);
  void TouchLocked(std::list<Entry>::iterator entry, std::time_t now);
  std::shared_ptr<const std::string> LookupOrLoad(const std::string& key,
                                                  const std::string& identity, uint64_t offset,
                                                  uint64_t length,
                                                  const std::function<std::string()>& load);
  std::shared_ptr<const std::string> Load(const LanceObjectLocation& location,
                                          const std::string& identity, uint64_t offset,
                                          uint64_t length);

  mutable std::mutex lock_;
  std::list<Entry> entries_;
  size_t limit_ = 0;
};

}
