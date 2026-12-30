#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "duckdb/hyleon/functions/mcap/mcap_cache_expiry.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/object_cache_generation.hpp"
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {
namespace {

constexpr std::size_t kMcapObjectCacheMaxGenerations = 4096;

ObjectCacheGenerationTable& Generations() {
  static ObjectCacheGenerationTable generations(kMcapObjectCacheMaxGenerations);
  return generations;
}

std::shared_ptr<const std::string> Confined(const std::shared_ptr<const std::string>& bytes,
                                            uint64_t length) {
  if (length >= bytes->size()) {
    return bytes;
  }
  return std::make_shared<const std::string>(*bytes, 0, static_cast<size_t>(length));
}

}

uint64_t McapObjectCacheGeneration(const std::string& identity) {
  return Generations().Read(identity).generation;
}

ObjectCacheStamp McapObjectCacheStamp(const std::string& identity) {
  return Generations().Read(identity);
}

void InvalidateMcapObjectCaches(const LanceObjectLocation& location) {
  Generations().Invalidate(location.Identity());
}

std::size_t McapObjectCacheGenerationCapacity() {
  return Generations().Capacity();
}

std::size_t McapObjectCacheGenerationCount() {
  return Generations().Size();
}

ChunkCache& ChunkCache::Get() {
  static ChunkCache cache;
  return cache;
}

void ChunkCache::SetLimit(uint64_t bytes) {
  const auto clamped = static_cast<size_t>(std::min<uint64_t>(bytes, kMaxBytes));
  const std::lock_guard<std::mutex> guard(lock_);
  limit_ = clamped;
  EvictExpiredLocked(std::time(nullptr));
  TrimLocked();
}

size_t ChunkCache::Budget() const {
  const std::lock_guard<std::mutex> guard(lock_);
  return BudgetLocked();
}

size_t ChunkCache::Size() const {
  const std::lock_guard<std::mutex> guard(lock_);
  return entries_.size();
}

size_t ChunkCache::HeldBytes() const {
  const std::lock_guard<std::mutex> guard(lock_);
  return HeldBytesLocked();
}

void ChunkCache::Clear() {
  const std::lock_guard<std::mutex> guard(lock_);
  entries_.clear();
}

size_t ChunkCache::BudgetLocked() const {
  return limit_ == 0 ? static_cast<size_t>(kMinBytes) : limit_;
}

size_t ChunkCache::HeldBytesLocked() const {
  size_t bytes = 0;
  for (const auto& entry : entries_) {
    bytes += entry.held;
  }
  return bytes;
}

void ChunkCache::Expire(std::time_t now) {
  const std::lock_guard<std::mutex> guard(lock_);
  EvictExpiredLocked(now);
}

void ChunkCache::EvictExpiredLocked(std::time_t now) {
  EvictExpiredCacheEntriesFromFront(entries_, now, kMaxAgeSeconds,
                                    [](const Entry& entry) { return entry.used; });
}

void ChunkCache::TrimLocked() {
  while (!entries_.empty() &&
         (entries_.size() > kMaxEntries || HeldBytesLocked() > BudgetLocked())) {
    entries_.pop_front();
  }
}

void ChunkCache::TouchLocked(std::list<Entry>::iterator entry, std::time_t now) {
  entry->used = now;
  if (std::next(entry) != entries_.end()) {
    entries_.splice(entries_.end(), entries_, entry);
  }
}

void ChunkCache::StoreLocked(Entry entry, std::time_t now) {
  const auto stamp = McapObjectCacheStamp(entry.identity);
  if (stamp.generation != entry.generation || stamp.epoch != entry.epoch) {
    return;
  }
  if (entry.held > BudgetLocked()) {
    return;
  }
  for (auto existing = entries_.begin(); existing != entries_.end(); ++existing) {
    if (existing->key != entry.key || existing->generation != entry.generation ||
        existing->epoch != entry.epoch) {
      continue;
    }
    TouchLocked(existing, now);
    return;
  }
  while (!entries_.empty() && entries_.size() >= kMaxEntries) {
    entries_.pop_front();
  }
  entries_.push_back(std::move(entry));
  while (!entries_.empty() && HeldBytesLocked() > BudgetLocked()) {
    entries_.pop_front();
  }
}

std::shared_ptr<const std::string> ChunkCache::LookupOrLoad(
    const std::string& key, const std::string& identity, uint64_t offset, uint64_t length,
    const std::function<std::string()>& load) {
  const auto stamp = McapObjectCacheStamp(identity);
  {
    const std::lock_guard<std::mutex> guard(lock_);
    const auto now = std::time(nullptr);
    EvictExpiredLocked(now);
    for (auto entry = entries_.begin(); entry != entries_.end(); ++entry) {
      if (entry->key != key) {
        continue;
      }
      if (entry->generation != stamp.generation || entry->epoch != stamp.epoch) {
        entries_.erase(entry);
        break;
      }
      TouchLocked(entry, now);
      return Confined(entry->bytes, length);
    }
  }
  auto bytes = Confined(std::make_shared<const std::string>(load()), length);
  {
    const std::lock_guard<std::mutex> guard(lock_);
    const auto now = std::time(nullptr);
    EvictExpiredLocked(now);
    Entry entry;
    entry.key = key;
    entry.identity = identity;
    entry.generation = stamp.generation;
    entry.epoch = stamp.epoch;
    entry.offset = offset;
    entry.length = length;
    entry.bytes = bytes;
    entry.used = now;
    entry.held = bytes->size() + key.size() + sizeof(Entry);
    StoreLocked(std::move(entry), now);
  }
  return bytes;
}

std::shared_ptr<const std::string> ChunkCache::Load(const LanceObjectLocation& location,
                                                    const std::string& identity, uint64_t offset,
                                                    uint64_t length) {
  if (length > std::numeric_limits<uint64_t>::max() - offset) {
    throw InvalidInputException(
        "mcap: a read at offset %llu of %llu bytes overflows the 64-bit offset space", offset,
        length);
  }
  const auto load = [&location, offset, length]() {
    return ReadMcapObjectRange(location, offset, length);
  };
  return LookupOrLoad(identity + "|" + std::to_string(offset) + "|" + std::to_string(length),
                      identity, offset, length, load);
}

std::shared_ptr<const std::string> ChunkCache::ReadWhole(const LanceObjectLocation& location) {
  const auto identity = location.Identity();
  const auto load = [&location]() { return ReadMcapObject(location); };
  return LookupOrLoad(identity + "|whole", identity, 0, McapObjectSize(location), load);
}

std::shared_ptr<const std::string> ChunkCache::Read(const LanceObjectLocation& location,
                                                    uint64_t offset, uint64_t length) {
  return Load(location, location.Identity(), offset, length);
}

std::shared_ptr<const std::string> ChunkCache::ReadChunk(const LanceObjectLocation& location,
                                                         uint64_t offset, uint64_t length) {
  return Load(location, location.Identity(), offset, length);
}
}
