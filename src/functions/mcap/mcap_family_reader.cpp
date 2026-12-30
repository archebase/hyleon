#include "duckdb/hyleon/functions/mcap/mcap_family_reader.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "duckdb/hyleon/functions/mcap/mcap_channel_plan.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_codec.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_episode.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"

namespace duckdb::hyleon::functions::mcap {

bool FamilyOf(const McapTopic& topic, SampleTopic& out) {
  if (topic.message_encoding != "cdr") {
    return false;
  }
  if (topic.schema_name == "sensor_msgs/msg/Image") {
    out.family = SampleFamily::Image;
    return true;
  }
  if (topic.schema_name == "sensor_msgs/msg/CameraInfo") {
    out.family = SampleFamily::CameraInfo;
    return true;
  }
  if (topic.schema_name == "sensor_msgs/msg/CompressedImage") {
    out.family = SampleFamily::CompressedImage;
    return true;
  }
  if (topic.schema_name == "geometry_msgs/msg/PoseStamped" ||
      topic.schema_name == "geometry_msgs/msg/PoseArray") {
    out.family = SampleFamily::Pose;
    out.pose_array = topic.schema_name == "geometry_msgs/msg/PoseArray";
    return true;
  }
  return false;
}

bool IsVideoTopic(const McapTopic& topic) {
  return topic.schema_name == "foxglove.CompressedVideo" && topic.message_encoding == "protobuf";
}

bool IsImuTopic(const McapTopic& topic) {
  return topic.schema_name == "sensor_msgs/msg/Imu" && topic.message_encoding == "cdr";
}

bool FamilyWants(McapFamily family, const McapTopic& topic) {
  switch (family) {
    case McapFamily::All:
      return true;
    case McapFamily::Video:
      return IsVideoTopic(topic);
    case McapFamily::Imu:
      return IsImuTopic(topic);
    default:
      break;
  }
  SampleTopic sample_topic;
  if (!FamilyOf(topic, sample_topic)) {
    return false;
  }
  switch (family) {
    case McapFamily::Images:
      return sample_topic.family == SampleFamily::Image;
    case McapFamily::CompressedImages:
      return sample_topic.family == SampleFamily::CompressedImage;
    case McapFamily::CameraInfos:
      return sample_topic.family == SampleFamily::CameraInfo;
    case McapFamily::Poses:
      return sample_topic.family == SampleFamily::Pose;
    default:
      return false;
  }
}

McapFamilyReader::McapFamilyReader(LanceObjectLocation location,
                                   std::shared_ptr<const McapSummary> summary, McapFamily family,
                                   McapTimeWindow window)
    : location_(std::move(location)),
      summary_(std::move(summary)),
      window_(window),
      plan_(*summary_, family),
      family_(family) {
  if (plan_.whole_file) {
    return;
  }
  if (plan_.wanted.empty()) {
    return;
  }
  cursor_.emplace(
      location_, summary_, [this](const McapChunkSummary& chunk) { return plan_.Accepts(chunk); },
      window_);
}

bool McapFamilyReader::InWindow(uint64_t log_time_ns) const {
  if (window_.start_ns != 0 && log_time_ns < window_.start_ns) {
    return false;
  }
  if (window_.end_ns != 0 && log_time_ns > window_.end_ns) {
    return false;
  }
  return true;
}

void McapFamilyReader::ClearTracks() {
  imu_tracks_.clear();
  image_tracks_.clear();
  camera_info_tracks_.clear();
  compressed_image_tracks_.clear();
  pose_tracks_.clear();
}

bool McapFamilyReader::HasSamples() const {
  return !imu_tracks_.empty() || !image_tracks_.empty() || !camera_info_tracks_.empty() ||
         !compressed_image_tracks_.empty() || !pose_tracks_.empty();
}

void McapFamilyReader::DecodeMessage(const McapRecord& record, idx_t topic_index) {
  DecodeSample(whole_file_read_ ? topics_[topic_index] : plan_.topics[topic_index],
               McapMessageView::FromRecord(record));
}

void McapFamilyReader::DecodeSample(const McapTopic& topic, const McapMessageView& message) {
  const auto log_time_ns = message.log_time_ns;
  if (IsImuTopic(topic)) {
    const auto decoded = DecodeImu(message.payload);
    McapImuSample sample;
    sample.log_time_ns = log_time_ns;
    sample.orientation = decoded.orientation;
    sample.orientation_covariance = decoded.orientation_covariance;
    sample.angular_velocity = decoded.angular_velocity;
    sample.angular_velocity_covariance = decoded.angular_velocity_covariance;
    sample.linear_acceleration = decoded.linear_acceleration;
    sample.linear_acceleration_covariance = decoded.linear_acceleration_covariance;
    FindOrAddTrack(imu_tracks_, topic, SameTrackName).samples.push_back(sample);
    return;
  }
  SampleTopic sample_topic;
  if (!FamilyOf(topic, sample_topic)) {
    return;
  }
  switch (sample_topic.family) {
    case SampleFamily::Image: {
      const auto decoded = DecodeImage(message.payload);
      McapImageSample sample;
      sample.log_time_ns = log_time_ns;
      sample.width = decoded.width;
      sample.height = decoded.height;
      sample.step = decoded.step;
      sample.encoding = std::string(decoded.encoding);
      sample.is_bigendian = decoded.is_bigendian;
      sample.data = std::string(decoded.data);
      FindOrAddTrack(image_tracks_, topic, SameTrackName).samples.push_back(std::move(sample));
      break;
    }
    case SampleFamily::CameraInfo: {
      const auto decoded = DecodeCameraInfo(message.payload);
      McapCameraInfoSample sample;
      sample.log_time_ns = log_time_ns;
      sample.width = decoded.width;
      sample.height = decoded.height;
      sample.frame_id = std::string(decoded.frame_id);
      sample.distortion_model = std::string(decoded.distortion_model);
      sample.k = decoded.k;
      sample.r = decoded.r;
      sample.p = decoded.p;
      sample.distortion.assign(
          decoded.distortion.begin(),
          decoded.distortion.begin() + static_cast<int64_t>(decoded.distortion_count));
      FindOrAddTrack(camera_info_tracks_, topic, SameTrackName)
          .samples.push_back(std::move(sample));
      break;
    }
    case SampleFamily::CompressedImage: {
      const auto decoded = DecodeCompressedImage(message.payload);
      McapCompressedImageSample sample;
      sample.log_time_ns = log_time_ns;
      sample.format = std::string(decoded.format);
      sample.data = std::string(decoded.data);
      FindOrAddTrack(compressed_image_tracks_, topic, SameTrackName)
          .samples.push_back(std::move(sample));
      break;
    }
    case SampleFamily::Pose: {
      auto& track = FindOrAddTrack(pose_tracks_, topic, SameTrackName);
      const auto log_time = log_time_ns;
      auto append = [&](uint32_t element_index, const std::array<double, 3>& position,
                        const std::array<double, 4>& orientation) {
        track.samples.push_back(McapPoseSample{.log_time_ns = log_time,
                                               .element_index = element_index,
                                               .position = position,
                                               .orientation = orientation});
      };
      if (sample_topic.pose_array) {
        DecodePoseArray(message.payload, append);
      } else {
        DecodePoseStamped(message.payload, append);
      }
      break;
    }
  }
}

void McapFamilyReader::ReadWholeFile() {
  if (whole_file_read_) {
    return;
  }
  whole_file_read_ = true;
  const auto messages = ScanMcapWholeFileMessages(
      location_, McapObjectSize(location_),
      [&](const McapWholeFileRecord& entry) { return InWindow(entry.record->log_time_ns); });
  VisitWholeFileMessages(
      messages, [&](const McapTopic& topic, const std::vector<McapMessageView>& channel_messages) {
        topics_.push_back(topic);
        if (!FamilyWants(family_, topic)) {
          return;
        }
        for (const auto& message : channel_messages) {
          DecodeSample(topic, message);
        }
      });
}

namespace {

bool IsSampleTopic(const McapTopic& topic, McapFamily family) {
  if (IsVideoTopic(topic) || family == McapFamily::Video) {
    return false;
  }
  return FamilyWants(family, topic);
}

}

void McapFamilyReader::ConsumeWholeFileEntry(const McapWholeFileRecord& entry) {
  if (!InWindow(entry.record->log_time_ns)) {
    return;
  }
  if (whole_file_topics_.size() <= entry.channel_index) {
    whole_file_topics_.resize(entry.channel_index + 1);
  }
  auto& topic = whole_file_topics_[entry.channel_index];
  if (topic.channel_id != entry.record->channel_id) {
    topic = entry.topic == nullptr ? McapTopic{} : *entry.topic;
  }
  if (!IsSampleTopic(topic, family_)) {
    return;
  }
  DecodeSample(topic, McapMessageView::FromRecord(*entry.record));
}

bool McapFamilyReader::LoadNextChunk() {
  ClearTracks();
  if (plan_.whole_file) {
    ReadWholeFile();
    return HasSamples();
  }
  if (!cursor_) {
    return false;
  }
  McapChunkWindowCursor::Chunk chunk;
  while (cursor_->Next(chunk)) {
    VisitMcapChunkRecord(chunk.bytes, chunk.file_offset, [&](const McapRecord& record) {
      if (record.kind != McapRecord::Kind::Message) {
        return;
      }
      if (!plan_.Wants(record.channel_id) || !InWindow(record.log_time_ns)) {
        return;
      }
      DecodeMessage(record, plan_.IndexOf(record.channel_id));
    });
    if (HasSamples()) {
      return true;
    }
  }
  return false;
}

}
