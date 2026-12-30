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
#include "duckdb/hyleon/functions/mcap/mcap_channel_plan.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_episode.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_family_reader.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_function_common.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"

#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::CompressedVideoMessage;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WithoutSummaryPointer;

const std::vector<duckdb::hyleon::functions::mcap::McapFamily>& Families() {
  static const std::vector<duckdb::hyleon::functions::mcap::McapFamily> families = {
      duckdb::hyleon::functions::mcap::McapFamily::All,
      duckdb::hyleon::functions::mcap::McapFamily::Video,
      duckdb::hyleon::functions::mcap::McapFamily::Imu,
      duckdb::hyleon::functions::mcap::McapFamily::Images,
      duckdb::hyleon::functions::mcap::McapFamily::CompressedImages,
      duckdb::hyleon::functions::mcap::McapFamily::CameraInfos,
      duckdb::hyleon::functions::mcap::McapFamily::Poses};
  return families;
}

duckdb::hyleon::functions::mcap::McapChannelSummary Channel(uint16_t channel_id,
                                                            const std::string& topic,
                                                            const std::string& schema_name,
                                                            const std::string& message_encoding) {
  duckdb::hyleon::functions::mcap::McapChannelSummary channel;
  channel.channel_id = channel_id;
  channel.schema_id = channel_id;
  channel.topic = topic;
  channel.schema_name = schema_name;
  channel.message_encoding = message_encoding;
  return channel;
}

duckdb::hyleon::functions::mcap::McapSummary MixedSummary() {
  duckdb::hyleon::functions::mcap::McapSummary summary;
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
    duckdb::hyleon::functions::mcap::McapChunkSummary entry;
    entry.chunk_start_offset = static_cast<uint64_t>(chunk) * 100U;
    entry.chunk_length = 50;
    entry.message_start_time = 1000;
    entry.message_end_time = 2000;
    entry.channels = chunk == 1 ? std::vector<uint16_t>{3, 7} : std::vector<uint16_t>{1, 2};
    summary.chunks.push_back(std::move(entry));
  }
  return summary;
}

std::vector<duckdb::hyleon::functions::mcap::McapTopic> LegacyTopics(
    const duckdb::hyleon::functions::mcap::McapSummary& summary,
    duckdb::hyleon::functions::mcap::McapFamily family) {
  std::vector<duckdb::hyleon::functions::mcap::McapTopic> topics;
  for (const auto& channel : summary.channels) {
    auto topic = duckdb::hyleon::functions::mcap::TopicOf(channel);
    if (duckdb::hyleon::functions::mcap::FamilyWants(family, topic)) {
      topics.push_back(std::move(topic));
    }
  }
  return topics;
}

std::vector<duckdb::hyleon::functions::mcap::McapTopic> LegacyVideoTopics(
    const duckdb::hyleon::functions::mcap::McapSummary& summary) {
  std::vector<duckdb::hyleon::functions::mcap::McapTopic> topics;
  for (const auto& channel : summary.channels) {
    if (!duckdb::hyleon::functions::mcap::IsVideoTopic(
            duckdb::hyleon::functions::mcap::TopicOf(channel))) {
      continue;
    }
    topics.push_back(duckdb::hyleon::functions::mcap::TopicOf(channel));
  }
  return topics;
}

void RequireSameTopics(const std::vector<duckdb::hyleon::functions::mcap::McapTopic>& actual,
                       const std::vector<duckdb::hyleon::functions::mcap::McapTopic>& expected) {
  REQUIRE((actual.size() == expected.size()));
  for (size_t index = 0; index < expected.size(); index++) {
    REQUIRE((actual[index].channel_id == expected[index].channel_id));
    REQUIRE((actual[index].topic == expected[index].topic));
    REQUIRE((actual[index].schema_name == expected[index].schema_name));
    REQUIRE((actual[index].message_encoding == expected[index].message_encoding));
  }
}

void RequireSameWanted(const std::map<uint16_t, duckdb::idx_t>& wanted,
                       const std::vector<duckdb::hyleon::functions::mcap::McapTopic>& topics) {
  REQUIRE((wanted.size() == topics.size()));
  for (duckdb::idx_t index = 0; index < topics.size(); index++) {
    const auto found = wanted.find(topics[index].channel_id);
    REQUIRE((found != wanted.end()));
    REQUIRE((found->second == index));
  }
}

std::string SummarylessVideoContainer() {
  const std::vector<bool> keyframes = {true, false, true};
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  for (const auto keyframe : keyframes) {
    const auto index = static_cast<int64_t>(messages.size());
    std::string frame("\x00\x00\x00\x01", 4);
    frame.push_back(static_cast<char>(keyframe ? 0x65 : 0x41));
    frame.append(static_cast<size_t>(duckdb::hyleon::functions::mcap::kMcapRecordWindowBytes),
                 static_cast<char>(0x88));
    messages.push_back(CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + index, static_cast<uint32_t>(index), frame}));
  }
  return WithoutSummaryPointer(
      duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon"));
}

}

TEST_CASE("the channel plan picks what every family wants", "[mcap_channel_plan]") {
  const auto summary = MixedSummary();
  for (const auto family : Families()) {
    const duckdb::hyleon::functions::mcap::McapChannelPlan plan(summary, family);
    const auto expected = LegacyTopics(summary, family);
    RequireSameTopics(plan.topics, expected);
    RequireSameWanted(plan.wanted, expected);
    REQUIRE_FALSE(plan.whole_file);
    for (const auto& topic : expected) {
      REQUIRE(plan.Wants(topic.channel_id));
    }
    REQUIRE_FALSE((plan.Wants(7) && family != duckdb::hyleon::functions::mcap::McapFamily::All));
  }
  const duckdb::hyleon::functions::mcap::McapChannelPlan video(
      summary, duckdb::hyleon::functions::mcap::McapFamily::Video);
  RequireSameTopics(video.topics, LegacyVideoTopics(summary));
}

TEST_CASE("the channel plan keeps the declared order of its channels", "[mcap_channel_plan]") {
  auto summary = MixedSummary();
  const duckdb::hyleon::functions::mcap::McapChannelPlan plan(
      summary, duckdb::hyleon::functions::mcap::McapFamily::All);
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
  duckdb::hyleon::functions::mcap::AppendChannelMessage(buckets, 2, 20);
  duckdb::hyleon::functions::mcap::AppendChannelMessage(buckets, 0, 10);
  duckdb::hyleon::functions::mcap::AppendChannelMessage(buckets, 2, 21);
  REQUIRE((buckets.size() == 3));
  REQUIRE((buckets[0] == std::vector<int>{10}));
  REQUIRE(buckets[1].empty());
  REQUIRE((buckets[2] == std::vector<int>{20, 21}));
}

TEST_CASE("a message view carries the timing fields and an owned payload of its record",
          "[mcap_channel_plan]") {
  duckdb::hyleon::functions::mcap::McapRecord record;
  record.log_time_ns = 11;
  record.publish_time_ns = 22;
  record.sequence = 33;
  record.payload = "payload-bytes";
  const auto view = duckdb::hyleon::functions::mcap::McapMessageView::FromRecord(record);
  REQUIRE((view.log_time_ns == 11));
  REQUIRE((view.publish_time_ns == 22));
  REQUIRE((view.sequence == 33));
  REQUIRE((view.payload == "payload-bytes"));
}

TEST_CASE("a summary that cannot drive chunk reads plans a whole-file scan",
          "[mcap_channel_plan]") {
  const auto listing = duckdb::hyleon::functions::mcap::McapChannelPlan(
      MixedSummary(), duckdb::hyleon::functions::mcap::McapFamily::All);
  REQUIRE_FALSE(listing.whole_file);

  duckdb::hyleon::functions::mcap::McapSummary no_chunks;
  no_chunks.has_summary = true;
  no_chunks.channels = MixedSummary().channels;
  REQUIRE(duckdb::hyleon::functions::mcap::McapChannelPlan(
              no_chunks, duckdb::hyleon::functions::mcap::McapFamily::All)
              .whole_file);
  REQUIRE_FALSE(duckdb::hyleon::functions::mcap::McapChannelPlan::CoversOnlyChunks(no_chunks));

  const duckdb::hyleon::functions::mcap::McapSummary empty;
  const duckdb::hyleon::functions::mcap::McapChannelPlan unannounced(
      empty, duckdb::hyleon::functions::mcap::McapFamily::All);
  REQUIRE(unannounced.whole_file);
  REQUIRE(unannounced.topics.empty());
  REQUIRE(unannounced.wanted.empty());
  REQUIRE_FALSE(duckdb::hyleon::functions::mcap::McapChannelPlan::DeclaredChannels(empty));
}

TEST_CASE("the chunk acceptance keeps exactly the chunks that carry a wanted channel",
          "[mcap_channel_plan]") {
  const auto summary = MixedSummary();
  struct Case {
    std::vector<uint16_t> carried;
    duckdb::hyleon::functions::mcap::McapFamily family;
    bool accepted;
  };
  const std::vector<Case> cases = {
      {{1, 2}, duckdb::hyleon::functions::mcap::McapFamily::Video, true},
      {{3, 7}, duckdb::hyleon::functions::mcap::McapFamily::Video, false},
      {{3, 7}, duckdb::hyleon::functions::mcap::McapFamily::Images, true},
      {{3, 7}, duckdb::hyleon::functions::mcap::McapFamily::All, true},
      {{}, duckdb::hyleon::functions::mcap::McapFamily::All, false},
      {{9}, duckdb::hyleon::functions::mcap::McapFamily::Imu, false},
  };
  for (const auto& entry : cases) {
    const duckdb::hyleon::functions::mcap::McapChannelPlan plan(summary, entry.family);
    duckdb::hyleon::functions::mcap::McapChunkSummary chunk;
    chunk.channels = entry.carried;
    REQUIRE((plan.Accepts(chunk) == entry.accepted));
  }
}

TEST_CASE("a summaryless video file is scanned once on the access unit path",
          "[mcap_channel_plan]") {
  const ScratchPath path("/tmp/hyleon_mcap_channel_plan_whole_file.mcap");
  const auto bytes = SummarylessVideoContainer();
  WriteBytes(path, bytes);

  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;
  const auto summary = duckdb::hyleon::functions::mcap::OpenEpisodeSummary(location);
  REQUIRE(summary->channels.empty());
  REQUIRE(summary->chunks.empty());

  const auto object_size = duckdb::hyleon::functions::mcap::McapObjectSize(location);
  uint64_t scans = 0;
  duckdb::hyleon::functions::mcap::VisitMcapObjectRecords(
      location, object_size, [&](const duckdb::hyleon::functions::mcap::McapRecord& record) {
        if (record.kind == duckdb::hyleon::functions::mcap::McapRecord::Kind::Message) {
          scans++;
        }
        return true;
      });
  const auto messages = scans;

  duckdb::hyleon::functions::mcap::McapAccessUnitReader reader(location, summary);
  uint64_t units = 0;
  duckdb::hyleon::functions::mcap::McapAccessUnit unit;
  while (reader.Next(unit)) {
    units++;
  }
  REQUIRE((units == messages));
  REQUIRE((units == 3));
  REQUIRE((duckdb::hyleon::functions::mcap::McapObjectSize(location) == bytes.size()));
}

namespace {

void RequireWholeFileScanCounts(const duckdb::hyleon::functions::mcap::McapWholeFileScan& scan) {
  REQUIRE((scan.profile == "ros2"));
  REQUIRE((scan.library == "hyleon"));
  REQUIRE(scan.has_statistics);
}

void RequireEpisodeCounts(const duckdb::hyleon::functions::mcap::McapEpisode& episode,
                          uint64_t messages,
                          const std::vector<duckdb::hyleon::functions::mcap::McapTopic>& declared) {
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
  WriteBytes(path, duckdb::hyleon::functions::mcap::WriteMcap(ImageMessages(), "ros2", "hyleon"));

  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;
  uint64_t messages = 0;
  duckdb::hyleon::functions::mcap::McapRecord::Kind last_kind =
      duckdb::hyleon::functions::mcap::McapRecord::Kind::Header;
  const auto scan = duckdb::hyleon::functions::mcap::ScanMcapWholeFile(
      location, duckdb::hyleon::functions::mcap::McapObjectSize(location),
      [&](const duckdb::hyleon::functions::mcap::McapWholeFileRecord& record) {
        messages++;
        last_kind = record.record->kind;
        return true;
      });
  REQUIRE((messages == 3));
  REQUIRE((last_kind == duckdb::hyleon::functions::mcap::McapRecord::Kind::Message));
  RequireWholeFileScanCounts(scan);

  const auto declared = duckdb::hyleon::functions::mcap::McapWholeFileTopicList(location);
  REQUIRE((declared.size() == 2));
  REQUIRE((declared[0].topic == "/cam_0/image_raw"));

  const duckdb::hyleon::functions::mcap::McapEpisode episode(
      location, std::make_shared<const duckdb::hyleon::functions::mcap::McapSummary>(),
      duckdb::hyleon::functions::mcap::McapFamily::All);
  RequireEpisodeCounts(episode, messages, declared);
}
