#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/constants.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

enum class McapFamily : uint8_t;

struct McapWholeFileCounts {
  uint64_t message_count = 0;
  std::optional<uint64_t> first_log_time_ns;
  std::optional<uint64_t> last_log_time_ns;
};

struct McapWholeFileRecord {
  const McapRecord* record;
  const McapTopic* topic;
  idx_t channel_index;
};

struct McapMessageView {
  uint64_t log_time_ns = 0;
  uint64_t publish_time_ns = 0;
  uint32_t sequence = 0;
  std::string payload;

  static McapMessageView FromRecord(const McapRecord& record) {
    return McapMessageView{record.log_time_ns, record.publish_time_ns, record.sequence,
                           std::string(record.payload)};
  }
};

struct McapWholeFileScan {
  std::string profile;
  std::string library;
  bool has_statistics = false;
  uint64_t statistics_message_count = 0;
  std::map<uint16_t, McapWholeFileCounts> counts;
  std::vector<McapChannelSummary> channels;
  std::vector<McapTopic> topics;
  std::map<uint16_t, idx_t> topic_of;
  std::set<uint16_t> declared;
  std::map<uint16_t, std::string> schema_names;

  void AdmitChannel(const McapRecord& record);
  void AdmitSchema(const McapRecord& record);
  [[nodiscard]] const McapTopic* TopicAt(uint16_t channel_id) const;
  [[nodiscard]] bool Wants(uint16_t channel_id) const;
  [[nodiscard]] idx_t IndexOf(uint16_t channel_id) const;
};

class McapChannelPlan {
public:
  McapChannelPlan(const McapSummary& summary, McapFamily family);

  [[nodiscard]] bool Wants(uint16_t channel_id) const {
    return wanted.find(channel_id) != wanted.end();
  }

  [[nodiscard]] idx_t IndexOf(uint16_t channel_id) const {
    return wanted.find(channel_id)->second;
  }

  [[nodiscard]] bool Accepts(const McapChunkSummary& chunk) const;

  [[nodiscard]] static bool DeclaredChannels(const McapSummary& summary);
  [[nodiscard]] static bool CoversOnlyChunks(const McapSummary& summary);

  static std::vector<McapTopic> WantedTopics(const std::vector<McapChannelSummary>& channels,
                                             McapFamily family, std::map<uint16_t, idx_t>& wanted);

  std::map<uint16_t, idx_t> wanted;
  std::vector<McapTopic> topics;
  bool whole_file = false;
};

void WalkMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                           const std::function<bool(const McapRecord&)>& visit);

void VisitMcapObjectChunks(const LanceObjectLocation& location, uint64_t object_size,
                           const McapChannelPlan& plan,
                           const std::function<void(const McapRecord&, idx_t)>& visit);

McapWholeFileScan ScanMcapWholeFile(const LanceObjectLocation& location, uint64_t object_size,
                                    const std::function<bool(const McapWholeFileRecord&)>& visit);

struct McapWholeFileMessages {
  McapWholeFileScan scan;
  std::vector<std::vector<McapMessageView>> per_channel;
};

McapWholeFileMessages ScanMcapWholeFileMessages(
    const LanceObjectLocation& location, uint64_t object_size,
    const std::function<bool(const McapWholeFileRecord&)>& on_message = {});

std::vector<McapTopic> McapWholeFileTopicList(const LanceObjectLocation& location);

template <class MESSAGE>
void AppendChannelMessage(std::vector<std::vector<MESSAGE>>& buckets, idx_t channel_index,
                          MESSAGE message) {
  if (buckets.size() <= channel_index) {
    buckets.resize(channel_index + 1);
  }
  buckets[channel_index].push_back(std::move(message));
}

template <class VISIT>
void VisitWholeFileMessages(const McapWholeFileMessages& messages, const VISIT& visit) {
  const auto topic_count = messages.scan.topics.size();
  const auto channel_count = messages.per_channel.size();
  for (idx_t index = 0; index < topic_count && index < channel_count; index++) {
    visit(messages.scan.topics[index], messages.per_channel[index]);
  }
}

}
