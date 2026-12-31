#include "catch.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/sql/functions/mcap_channel_plan.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"
#include "hyleon/sql/functions/mcap_family_reader.hpp"
#include "hyleon/sql/functions/mcap_function_common.hpp"
#include "hyleon/sql/functions/mcap_source.hpp"
#include "hyleon/sql/functions/mcap_writer.hpp"
#include "hyleon/storage/lance_common.hpp"

#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"

using namespace hyleon::sql;
using namespace hyleon::storage;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::CompressedVideoMessage;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WithoutSummaryPointer;

const std::vector<hyleon::sql::McapFamily>& Families() {
  static const std::vector<hyleon::sql::McapFamily> families = {
      hyleon::sql::McapFamily::All,
      hyleon::sql::McapFamily::Video,
      hyleon::sql::McapFamily::Imu,
      hyleon::sql::McapFamily::Images,
      hyleon::sql::McapFamily::CompressedImages,
      hyleon::sql::McapFamily::CameraInfos,
      hyleon::sql::McapFamily::Poses};
  return families;
}

hyleon::sql::McapChannelSummary Channel(uint16_t channel_id, const std::string& topic,
                                        const std::string& schema_name,
                                        const std::string& message_encoding) {
  hyleon::sql::McapChannelSummary channel;
  channel.channel_id = channel_id;
  channel.schema_id = channel_id;
  channel.topic = topic;
  channel.schema_name = schema_name;
  channel.message_encoding = message_encoding;
  return channel;
}

hyleon::sql::McapSummary MixedSummary() {
  hyleon::sql::McapSummary summary;
  summary.has_summary = true;
  summary.channels.push_back(
      Channel(1, "/cam_0/compressed", "foxglove.CompressedVideo", "protobuf"));
  summary.channels.push_back(Channel(2, "/imu", "sensor_msgs/msg/Imu", "cdr"));
  summary.channels.push_back(Channel(3, "/cam_0/image_raw", "sensor_msgs/msg/Image", "cdr"));
  summary.channels.push_back(
      Channel(4, "/cam_0/image/compressed", "sensor_msgs/msg/CompressedImage", "cdr"));
  summary.channels.push_back(Channel(5, "/cam_0/camera_info", "sensor_msgs/msg/CameraInfo", "cdr"));
  summary.channels.push_back(Channel(6, "/tracked_pose", "geometry_msgs/msg/PoseStamped", "cdr"));
  summary.channels.push_back(Channel(7, "/unrelated", "std_msgs/msg/String", "cdr"));
  for (uint16_t chunk = 0; chunk < 3; chunk++) {
    hyleon::sql::McapChunkSummary entry;
    entry.chunk_start_offset = static_cast<uint64_t>(chunk) * 100U;
    entry.chunk_length = 50;
    entry.message_start_time = 1000;
    entry.message_end_time = 2000;
    entry.channels = chunk == 1 ? std::vector<uint16_t>{3, 7} : std::vector<uint16_t>{1, 2};
    summary.chunks.push_back(std::move(entry));
  }
  return summary;
}

std::vector<hyleon::sql::McapTopic> LegacyTopics(const hyleon::sql::McapSummary& summary,
                                                 hyleon::sql::McapFamily family) {
  std::vector<hyleon::sql::McapTopic> topics;
  for (const auto& channel : summary.channels) {
    auto topic = hyleon::sql::TopicOf(channel);
    if (hyleon::sql::FamilyWants(family, topic)) {
      topics.push_back(std::move(topic));
    }
  }
  return topics;
}

std::vector<hyleon::sql::McapTopic> LegacyVideoTopics(const hyleon::sql::McapSummary& summary) {
  std::vector<hyleon::sql::McapTopic> topics;
  for (const auto& channel : summary.channels) {
    if (!hyleon::sql::IsVideoTopic(hyleon::sql::TopicOf(channel))) {
      continue;
    }
    topics.push_back(hyleon::sql::TopicOf(channel));
  }
  return topics;
}

void RequireSameTopics(const std::vector<hyleon::sql::McapTopic>& actual,
                       const std::vector<hyleon::sql::McapTopic>& expected) {
  REQUIRE((actual.size() == expected.size()));
  for (size_t index = 0; index < expected.size(); index++) {
    REQUIRE((actual[index].channel_id == expected[index].channel_id));
    REQUIRE((actual[index].topic == expected[index].topic));
    REQUIRE((actual[index].schema_name == expected[index].schema_name));
    REQUIRE((actual[index].message_encoding == expected[index].message_encoding));
  }
}

void RequireSameWanted(const std::map<uint16_t, duckdb::idx_t>& wanted,
                       const std::vector<hyleon::sql::McapTopic>& topics) {
  REQUIRE((wanted.size() == topics.size()));
  for (duckdb::idx_t index = 0; index < topics.size(); index++) {
    const auto found = wanted.find(topics[index].channel_id);
    REQUIRE((found != wanted.end()));
    REQUIRE((found->second == index));
  }
}

std::string SummarylessVideoContainer() {
  const std::vector<bool> keyframes = {true, false, true};
  std::vector<hyleon::sql::McapMessage> messages;
  for (const auto keyframe : keyframes) {
    const auto index = static_cast<int64_t>(messages.size());
    std::string frame("\x00\x00\x00\x01", 4);
    frame.push_back(static_cast<char>(keyframe ? 0x65 : 0x41));
    frame.append(static_cast<size_t>(hyleon::sql::kMcapRecordWindowBytes), static_cast<char>(0x88));
    messages.push_back(CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + index, static_cast<uint32_t>(index), frame}));
  }
  return WithoutSummaryPointer(hyleon::sql::WriteMcap(messages, "ros2", "hyleon"));
}

}

TEST_CASE("the channel plan picks what every family wants", "[mcap_channel_plan]") {
  const auto summary = MixedSummary();
  for (const auto family : Families()) {
    const hyleon::sql::McapChannelPlan plan(summary, family);
    const auto expected = LegacyTopics(summary, family);
    RequireSameTopics(plan.topics, expected);
    RequireSameWanted(plan.wanted, expected);
    REQUIRE_FALSE(plan.whole_file);
    for (const auto& topic : expected) {
      REQUIRE(plan.Wants(topic.channel_id));
    }
    REQUIRE_FALSE((plan.Wants(7) && family != hyleon::sql::McapFamily::All));
  }
  const hyleon::sql::McapChannelPlan video(summary, hyleon::sql::McapFamily::Video);
  RequireSameTopics(video.topics, LegacyVideoTopics(summary));
}

TEST_CASE("the channel plan keeps the declared order of its channels", "[mcap_channel_plan]") {
  auto summary = MixedSummary();
  const hyleon::sql::McapChannelPlan plan(summary, hyleon::sql::McapFamily::All);
  REQUIRE((plan.topics.size() == summary.channels.size()));
  for (size_t index = 0; index < summary.channels.size(); index++) {
    REQUIRE((plan.topics[index].channel_id == summary.channels[index].channel_id));
    REQUIRE((plan.IndexOf(plan.topics[index].channel_id) == static_cast<duckdb::idx_t>(index)));
  }
  REQUIRE((plan.wanted.size() == plan.topics.size()));
}

TEST_CASE("a message bucket opens every missing channel slot before it appends",
          "[mcap_channel_plan]") {
  std::vector<std::vector<int>> buckets;
  hyleon::sql::AppendChannelMessage(buckets, 2, 20);
  hyleon::sql::AppendChannelMessage(buckets, 0, 10);
  hyleon::sql::AppendChannelMessage(buckets, 2, 21);
  REQUIRE((buckets.size() == 3));
  REQUIRE((buckets[0] == std::vector<int>{10}));
  REQUIRE(buckets[1].empty());
  REQUIRE((buckets[2] == std::vector<int>{20, 21}));
}

TEST_CASE("a message view carries the timing fields and an owned payload of its record",
          "[mcap_channel_plan]") {
  hyleon::sql::McapRecord record;
  record.log_time_ns = 11;
  record.publish_time_ns = 22;
  record.sequence = 33;
  record.payload = "payload-bytes";
  const auto view = hyleon::sql::McapMessageView::FromRecord(record);
  REQUIRE((view.log_time_ns == 11));
  REQUIRE((view.publish_time_ns == 22));
  REQUIRE((view.sequence == 33));
  REQUIRE((view.payload == "payload-bytes"));
}

TEST_CASE("a summary that cannot drive chunk reads plans a whole-file scan",
          "[mcap_channel_plan]") {
  const auto listing = hyleon::sql::McapChannelPlan(MixedSummary(), hyleon::sql::McapFamily::All);
  REQUIRE_FALSE(listing.whole_file);

  hyleon::sql::McapSummary no_chunks;
  no_chunks.has_summary = true;
  no_chunks.channels = MixedSummary().channels;
  REQUIRE(hyleon::sql::McapChannelPlan(no_chunks, hyleon::sql::McapFamily::All).whole_file);
  REQUIRE_FALSE(hyleon::sql::McapChannelPlan::CoversOnlyChunks(no_chunks));

  const hyleon::sql::McapSummary empty;
  const hyleon::sql::McapChannelPlan unannounced(empty, hyleon::sql::McapFamily::All);
  REQUIRE(unannounced.whole_file);
  REQUIRE(unannounced.topics.empty());
  REQUIRE(unannounced.wanted.empty());
  REQUIRE_FALSE(hyleon::sql::McapChannelPlan::DeclaredChannels(empty));
}

TEST_CASE("the chunk acceptance keeps exactly the chunks that carry a wanted channel",
          "[mcap_channel_plan]") {
  const auto summary = MixedSummary();
  struct Case {
    std::vector<uint16_t> carried;
    hyleon::sql::McapFamily family;
    bool accepted;
  };
  const std::vector<Case> cases = {
      {{1, 2}, hyleon::sql::McapFamily::Video, true},
      {{3, 7}, hyleon::sql::McapFamily::Video, false},
      {{3, 7}, hyleon::sql::McapFamily::Images, true},
      {{3, 7}, hyleon::sql::McapFamily::All, true},
      {{}, hyleon::sql::McapFamily::All, false},
      {{9}, hyleon::sql::McapFamily::Imu, false},
  };
  for (const auto& entry : cases) {
    const hyleon::sql::McapChannelPlan plan(summary, entry.family);
    hyleon::sql::McapChunkSummary chunk;
    chunk.channels = entry.carried;
    REQUIRE((plan.Accepts(chunk) == entry.accepted));
  }
}

TEST_CASE("a summaryless video file is scanned once on the access unit path",
          "[mcap_channel_plan]") {
  const ScratchPath path("/tmp/hyleon_mcap_channel_plan_whole_file.mcap");
  const auto bytes = SummarylessVideoContainer();
  WriteBytes(path, bytes);

  hyleon::storage::LanceObjectLocation location;
  location.uri = path;
  const auto summary = hyleon::sql::OpenEpisodeSummary(location);
  REQUIRE(summary->channels.empty());
  REQUIRE(summary->chunks.empty());

  const auto object_size = hyleon::sql::McapObjectSize(location);
  uint64_t scans = 0;
  hyleon::sql::VisitMcapObjectRecords(location, object_size,
                                      [&](const hyleon::sql::McapRecord& record) {
                                        if (record.kind == hyleon::sql::McapRecord::Kind::Message) {
                                          scans++;
                                        }
                                        return true;
                                      });
  const auto messages = scans;

  hyleon::sql::McapAccessUnitReader reader(location, summary);
  uint64_t units = 0;
  hyleon::sql::McapAccessUnit unit;
  while (reader.Next(unit)) {
    units++;
  }
  REQUIRE((units == messages));
  REQUIRE((units == 3));
  REQUIRE((hyleon::sql::McapObjectSize(location) == bytes.size()));
}

namespace {

void RequireWholeFileScanCounts(const hyleon::sql::McapWholeFileScan& scan) {
  REQUIRE((scan.profile == "ros2"));
  REQUIRE((scan.library == "hyleon"));
  REQUIRE(scan.has_statistics);
}

void RequireEpisodeCounts(const hyleon::sql::McapEpisode& episode, uint64_t messages,
                          const std::vector<hyleon::sql::McapTopic>& declared) {
  REQUIRE((episode.MessageCount() == messages));
  REQUIRE((episode.Topics().size() == declared.size()));
  REQUIRE((episode.Topics()[0].topic == declared[0].topic));
  REQUIRE((episode.Topics()[0].message_count == 2));
  REQUIRE((episode.Topics()[1].message_count == 1));
  const auto first = episode.Topics()[0].first_log_time_ns;
  REQUIRE(first.has_value());
  REQUIRE((first.value_or(0) == 1000000000ULL));
}

}

TEST_CASE("the shared whole-file scan records the same counts as the episode path",
          "[mcap_channel_plan]") {
  const ScratchPath path("/tmp/hyleon_mcap_channel_plan_counts.mcap");
  WriteBytes(path, hyleon::sql::WriteMcap(ImageMessages(), "ros2", "hyleon"));

  hyleon::storage::LanceObjectLocation location;
  location.uri = path;
  uint64_t messages = 0;
  hyleon::sql::McapRecord::Kind last_kind = hyleon::sql::McapRecord::Kind::Header;
  const auto scan =
      hyleon::sql::ScanMcapWholeFile(location, hyleon::sql::McapObjectSize(location),
                                     [&](const hyleon::sql::McapWholeFileRecord& record) {
                                       messages++;
                                       last_kind = record.record->kind;
                                       return true;
                                     });
  REQUIRE((messages == 3));
  REQUIRE((last_kind == hyleon::sql::McapRecord::Kind::Message));
  RequireWholeFileScanCounts(scan);

  const auto declared = hyleon::sql::McapWholeFileTopicList(location);
  REQUIRE((declared.size() == 2));
  REQUIRE((declared[0].topic == "/cam_0/image_raw"));

  const hyleon::sql::McapEpisode episode(
      location, std::make_shared<const hyleon::sql::McapSummary>(), hyleon::sql::McapFamily::All);
  RequireEpisodeCounts(episode, messages, declared);
}
