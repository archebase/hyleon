#include "duckdb/hyleon/functions/mcap/mcap_function_common.hpp"

#include <cstdint>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_cache_expiry.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_episode.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_options.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

namespace {

class SummaryCache {
public:
  static SummaryCache& Get() {
    static SummaryCache cache;
    return cache;
  }

  std::shared_ptr<const McapSummary> Open(const LanceObjectLocation& location) {
    const auto identity = location.Identity();
    const auto generation = McapObjectCacheGeneration(identity);
    {
      const std::lock_guard<std::mutex> guard(lock_);
      const auto now = std::time(nullptr);
      EvictExpired(now);
      for (auto entry = entries_.begin(); entry != entries_.end(); ++entry) {
        if (entry->identity != identity) {
          continue;
        }
        if (entry->generation != McapObjectCacheGeneration(identity)) {
          entries_.erase(entry);
          break;
        }
        entry->used = now;
        return entry->summary;
      }
    }
    std::shared_ptr<const McapSummary> summary =
        std::make_shared<const McapSummary>(ReadEpisodeSummary(location));
    const std::lock_guard<std::mutex> guard(lock_);
    const auto now = std::time(nullptr);
    EvictExpired(now);
    if (McapObjectCacheGeneration(identity) == generation) {
      entries_.push_back(Entry{identity, generation, summary, now});
      while (entries_.size() > kMaxEntries) {
        entries_.pop_front();
      }
    }
    return summary;
  }

private:
  struct Entry {
    std::string identity;
    uint64_t generation;
    std::shared_ptr<const McapSummary> summary;
    std::time_t used;
  };

  static constexpr size_t kMaxEntries = 16;
  static constexpr std::time_t kMaxAgeSeconds = 60;

  void EvictExpired(std::time_t now) {
    EvictExpiredCacheEntriesFromFront(entries_, now, kMaxAgeSeconds,
                                      [](const Entry& entry) { return entry.used; });
  }

  std::mutex lock_;
  std::deque<Entry> entries_;
};

}

McapTopic TopicOf(const McapChannelSummary& channel) {
  McapTopic topic;
  topic.channel_id = channel.channel_id;
  topic.schema_id = channel.schema_id;
  topic.topic = channel.topic;
  topic.schema_name = channel.schema_name;
  topic.message_encoding = channel.message_encoding;
  topic.message_count = channel.message_count;
  return topic;
}

LanceObjectLocation ResolveEpisodeLocation(ClientContext& context, TableFunctionBindInput& input,
                                           const char* function, bool configure_chunk_cache) {
  if (input.inputs.empty() || input.inputs[0].IsNull()) {
    throw InvalidInputException("%s needs an episode uri", function);
  }
  if (configure_chunk_cache) {
    ConfigureChunkCache(context);
  }
  return ResolveLanceObjectLocation(context, StringValue::Get(input.inputs[0]));
}

std::shared_ptr<const McapSummary> OpenEpisodeSummary(const LanceObjectLocation& location) {
  return SummaryCache::Get().Open(location);
}

}
