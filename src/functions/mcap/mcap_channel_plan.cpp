#include "duckdb/hyleon/functions/mcap/mcap_channel_plan.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_episode.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_family_reader.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_function_common.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

std::vector<McapTopic> McapChannelPlan::WantedTopics(
    const std::vector<McapChannelSummary>& channels, McapFamily family,
    std::map<uint16_t, idx_t>& wanted) {
  std::vector<McapTopic> topics;
  for (const auto& channel : channels) {
    auto topic = TopicOf(channel);
    if (!FamilyWants(family, topic)) {
      continue;
    }
    wanted[channel.channel_id] = topics.size();
    topics.push_back(std::move(topic));
  }
  return topics;
}

void WalkMcapObjectRecords(const LanceObjectLocation& location, uint64_t object_size,
                           const std::function<bool(const McapRecord&)>& visit) {
  VisitMcapObjectRecords(location, object_size, visit);
}

McapChannelPlan::McapChannelPlan(const McapSummary& summary, McapFamily family)
    : whole_file(summary.channels.empty() || summary.chunks.empty()) {
  topics = WantedTopics(summary.channels, family, wanted);
}

bool McapChannelPlan::Accepts(const McapChunkSummary& chunk) const {
  return std::ranges::any_of(chunk.channels, [this](uint16_t channel_id) {
    return wanted.find(channel_id) != wanted.end();
  });
}

bool McapChannelPlan::DeclaredChannels(const McapSummary& summary) {
  return !summary.channels.empty();
}

bool McapChannelPlan::CoversOnlyChunks(const McapSummary& summary) {
  return (!summary.has_summary || !summary.channels.empty()) && !summary.chunks.empty();
}

void VisitMcapObjectChunks(const LanceObjectLocation& location, uint64_t object_size,
                           const McapChannelPlan& plan,
                           const std::function<void(const McapRecord&, idx_t)>& visit) {
  WalkMcapObjectRecords(location, object_size, [&](const McapRecord& record) {
    if (record.kind != McapRecord::Kind::Message || !plan.Wants(record.channel_id)) {
      return true;
    }
    visit(record, plan.IndexOf(record.channel_id));
    return true;
  });
}

namespace {

void CountMessage(const McapRecord& record, McapWholeFileCounts& counts) {
  if (counts.message_count == 0 || record.log_time_ns < counts.first_log_time_ns) {
    counts.first_log_time_ns = record.log_time_ns;
  }
  if (counts.message_count == 0 || record.log_time_ns > counts.last_log_time_ns) {
    counts.last_log_time_ns = record.log_time_ns;
  }
  counts.message_count++;
}

}

void McapWholeFileScan::AdmitChannel(const McapRecord& record) {
  if (!declared.insert(record.channel_id).second) {
    return;
  }
  McapChannelSummary channel;
  channel.channel_id = record.channel_id;
  channel.schema_id = record.schema_id;
  channel.topic = std::string(record.topic);
  channel.message_encoding = std::string(record.message_encoding);
  channels.push_back(std::move(channel));
  topic_of.emplace(record.channel_id, topics.size());
  topics.push_back(TopicOf(channels.back()));
  const auto schema = schema_names.find(record.schema_id);
  if (schema != schema_names.end()) {
    topics.back().schema_name = schema->second;
  }
}

void McapWholeFileScan::AdmitSchema(const McapRecord& record) {
  const auto inserted = schema_names.emplace(record.schema_id, std::string(record.name));
  if (!inserted.second) {
    return;
  }
  for (auto& topic : topics) {
    if (topic.schema_id == record.schema_id) {
      topic.schema_name = inserted.first->second;
    }
  }
}

McapWholeFileScan ScanMcapWholeFile(const LanceObjectLocation& location, uint64_t object_size,
                                    const std::function<bool(const McapWholeFileRecord&)>& visit) {
  McapWholeFileScan scan;
  bool has_header = false;
  VisitMcapObjectRecords(location, object_size, [&](const McapRecord& record) {
    switch (record.kind) {
      case McapRecord::Kind::Header:
        if (!has_header) {
          scan.profile = std::string(record.profile);
          scan.library = std::string(record.library);
          has_header = true;
        }
        return true;
      case McapRecord::Kind::Statistics:
        scan.has_statistics = true;
        scan.statistics_message_count = record.message_count;
        return true;
      case McapRecord::Kind::Channel:
        scan.AdmitChannel(record);
        return true;
      case McapRecord::Kind::Schema:
        scan.AdmitSchema(record);
        return true;
      case McapRecord::Kind::Message: {
        if (!scan.declared.contains(record.channel_id)) {
          throw InvalidInputException("mcap: message on channel %u, which the file never declares",
                                      record.channel_id);
        }
        CountMessage(record, scan.counts[record.channel_id]);
        return visit(McapWholeFileRecord{.record = &record,
                                         .topic = scan.TopicAt(record.channel_id),
                                         .channel_index = scan.IndexOf(record.channel_id)});
      }
    }
    return true;
  });
  return scan;
}

McapWholeFileMessages ScanMcapWholeFileMessages(
    const LanceObjectLocation& location, uint64_t object_size,
    const std::function<bool(const McapWholeFileRecord&)>& on_message) {
  McapWholeFileMessages messages;
  messages.scan = ScanMcapWholeFile(location, object_size, [&](const McapWholeFileRecord& entry) {
    if (on_message && !on_message(entry)) {
      return true;
    }
    AppendChannelMessage(messages.per_channel, entry.channel_index,
                         McapMessageView::FromRecord(*entry.record));
    return true;
  });
  return messages;
}

const McapTopic* McapWholeFileScan::TopicAt(uint16_t channel_id) const {
  const auto index = topic_of.find(channel_id);
  return index == topic_of.end() ? nullptr : &topics[index->second];
}

bool McapWholeFileScan::Wants(uint16_t channel_id) const {
  return topic_of.contains(channel_id);
}

idx_t McapWholeFileScan::IndexOf(uint16_t channel_id) const {
  return topic_of.find(channel_id)->second;
}

std::vector<McapTopic> McapWholeFileTopicList(const LanceObjectLocation& location) {
  return ScanMcapWholeFile(location, McapObjectSize(location),
                           [](const McapWholeFileRecord&) { return true; })
      .topics;
}

}
