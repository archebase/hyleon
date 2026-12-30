#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/constants.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_channel_plan.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_h264.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {

struct McapVideoFrame {
  uint32_t frame_index = 0;
  uint32_t gop_index = 0;
  uint32_t frame_index_in_gop = 0;
  bool is_keyframe = false;
  uint32_t sequence = 0;
  uint64_t publish_time_ns = 0;
  uint64_t log_time_ns = 0;
  int64_t source_timestamp_ns = 0;
  std::string annexb;
};

struct McapVideoGop {
  std::string topic;
  uint32_t gop_index = 0;
  uint32_t first_frame_index = 0;
  uint32_t frame_count = 0;
  bool starts_with_keyframe = false;
  uint64_t prefix_bytes = 0;
  uint64_t start_log_time_ns = 0;
  uint64_t end_log_time_ns = 0;
  std::string segment;
  struct Frame {
    uint32_t frame_index = 0;
    uint32_t frame_index_in_gop = 0;
    bool is_keyframe = false;
    uint64_t log_time_ns = 0;
    int64_t source_timestamp_ns = 0;
    uint32_t sequence = 0;
    uint64_t publish_time_ns = 0;
    std::string payload_prefix;
    std::string payload_suffix;
    size_t offset = 0;
    size_t size = 0;
  };
  std::vector<Frame> frames;
};

struct McapVideoTrack {
  McapTopic topic;
  int32_t width = 0;
  int32_t height = 0;
  double fps = 0;
  bool decode_failed = false;
  std::string frame_id;
  std::vector<McapVideoFrame> frames;
};

struct McapImuSample {
  uint64_t log_time_ns = 0;
  std::array<double, 4> orientation{};
  std::array<double, 9> orientation_covariance{};
  std::array<double, 3> angular_velocity{};
  std::array<double, 9> angular_velocity_covariance{};
  std::array<double, 3> linear_acceleration{};
  std::array<double, 9> linear_acceleration_covariance{};
};

struct McapImageSample {
  uint64_t log_time_ns = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t step = 0;
  std::string encoding;
  bool is_bigendian = false;
  std::string data;
};

struct McapCameraInfoSample {
  uint64_t log_time_ns = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  std::string frame_id;
  std::string distortion_model;
  std::array<double, 9> k{};
  std::array<double, 9> r{};
  std::array<double, 12> p{};
  std::vector<double> distortion;
};

struct McapCompressedImageSample {
  uint64_t log_time_ns = 0;
  std::string format;
  std::string data;
};

struct McapPoseSample {
  uint64_t log_time_ns = 0;
  uint32_t element_index = 0;
  std::array<double, 3> position{};
  std::array<double, 4> orientation{};
};

template <class SAMPLE>
struct McapTrack {
  McapTopic topic;
  std::vector<SAMPLE> samples;
};

inline bool SameTrackChannel(const McapTopic& left, const McapTopic& right) {
  return left.channel_id == right.channel_id;
}

inline bool SameTrackName(const McapTopic& left, const McapTopic& right) {
  return left.topic == right.topic;
}

template <class TRACK, class SAME_TOPIC>
TRACK& FindOrAddTrack(std::vector<TRACK>& tracks, const McapTopic& topic, SAME_TOPIC same_topic) {
  for (auto& track : tracks) {
    if (same_topic(track.topic, topic)) {
      return track;
    }
  }
  TRACK created;
  created.topic = topic;
  tracks.push_back(std::move(created));
  return tracks.back();
}

template <class SAMPLE>
void MergeSampleTracks(const std::vector<McapTrack<SAMPLE>>& from,
                       std::vector<McapTrack<SAMPLE>>& to) {
  for (const auto& incoming : from) {
    auto& track = FindOrAddTrack(to, incoming.topic, SameTrackName);
    track.samples.insert(track.samples.end(), incoming.samples.begin(), incoming.samples.end());
  }
}

struct McapAccessUnit {
  std::string topic;
  uint64_t frame_index = 0;
  uint64_t log_time_ns = 0;
  uint32_t sequence = 0;
  uint64_t publish_time_ns = 0;
  int64_t source_timestamp_ns = 0;
  bool is_keyframe = false;
  std::string frame_id;
  std::string payload_prefix;
  std::string payload_suffix;
  std::string data;
};

class McapFamilyReader;

class McapAccessUnitReader {
public:
  McapAccessUnitReader(LanceObjectLocation location, std::shared_ptr<const McapSummary> summary,
                       McapTimeWindow window = {}, bool whole_gops = false);
  bool Next(McapAccessUnit& out);

private:
  void ScanWholeFile();
  [[nodiscard]] std::optional<McapAccessUnit> ReadWholeFileUnit(const McapMessageView& message,
                                                                uint16_t channel_id);
  void AddChunkRecords(std::string_view records, uint64_t offset);
  bool LoadChunk();

  LanceObjectLocation location_;
  std::shared_ptr<const McapSummary> summary_;
  std::map<uint16_t, std::string> channels_;
  std::map<uint16_t, uint64_t> frame_counts_;
  idx_t chunk_index_ = 0;
  McapTimeWindow window_;
  bool whole_gops_ = false;
  bool whole_file_ = false;
  McapChannelPlan plan_;
  std::optional<McapChunkWindowCursor> cursor_;
  std::vector<McapAccessUnit> rows_;
  idx_t offset_ = 0;
};

class McapGopReader {
public:
  McapGopReader(LanceObjectLocation location, std::shared_ptr<const McapSummary> summary,
                uint32_t gop_frames, McapTimeWindow window = {}, bool whole_gops = false);
  bool Next(McapVideoGop& out);

private:
  struct Pending {
    std::vector<McapAccessUnit> frames;
    uint32_t first_frame_index = 0;
    uint32_t gop_index = 0;
    std::string sps;
    std::string pps;
  };

  void Close(const std::string& topic);
  void CloseAll();
  bool Fill();
  [[nodiscard]] bool EmitGop(const McapVideoGop& gop) const;

  std::set<std::string> video_topics_;
  McapAccessUnitReader reader_;
  uint32_t gop_frames_ = 0;
  McapTimeWindow window_;
  bool whole_gops_ = false;
  bool done_ = false;
  std::map<std::string, Pending> pending_;
  std::set<std::string> crossed_;
  std::map<std::string, McapH264ParameterSets> parameter_sets_;
  std::deque<McapVideoGop> ready_;
};

enum class McapFamily : uint8_t { Video, Imu, Images, CompressedImages, CameraInfos, Poses, All };

class McapFamilyReader;

McapSummary ReadEpisodeSummary(const LanceObjectLocation& location);

class McapEpisode {
public:
  explicit McapEpisode(const LanceObjectLocation& location);

  McapEpisode(const LanceObjectLocation& location,
              const std::shared_ptr<const McapSummary>& summary, McapFamily family);

  explicit McapEpisode(const std::string& uri);

  const std::string& Profile() const {
    return profile_;
  }
  const std::string& Library() const {
    return library_;
  }
  uint64_t MessageCount() const {
    return message_count_;
  }
  uint64_t StartTimeNs() const {
    return start_time_ns_;
  }
  uint64_t EndTimeNs() const {
    return end_time_ns_;
  }

  const std::vector<McapTopic>& Topics() const {
    return topics_;
  }
  const std::vector<McapVideoTrack>& VideoTracks() const {
    return video_tracks_;
  }

  const std::vector<McapVideoGop>& Gops(idx_t video_index, uint32_t gop_frames) const;

  const std::vector<McapTrack<McapImuSample>>& ImuTracks() const {
    return imu_tracks_;
  }
  const std::vector<McapTrack<McapImageSample>>& ImageTracks() const {
    return image_tracks_;
  }
  const std::vector<McapTrack<McapCameraInfoSample>>& CameraInfoTracks() const {
    return camera_info_tracks_;
  }
  const std::vector<McapTrack<McapCompressedImageSample>>& CompressedImageTracks() const {
    return compressed_image_tracks_;
  }
  const std::vector<McapTrack<McapPoseSample>>& PoseTracks() const {
    return pose_tracks_;
  }

private:
  static void AppendVideoFrame(const McapTopic& topic, const McapMessageView& message,
                               std::vector<McapVideoTrack>& tracks);
  void MergeVideoTracks(std::vector<McapVideoTrack>& tracks);
  void LoadSampleTracks(const LanceObjectLocation& location,
                        const std::shared_ptr<const McapSummary>& summary, McapFamily family);
  void LoadVideoMessages(const LanceObjectLocation& location,
                         const std::shared_ptr<const McapSummary>& summary);
  void AppendWantedTopics(const McapChannelPlan& plan);
  void LoadWholeFile(const LanceObjectLocation& location);

  std::string profile_;
  std::string library_;
  uint64_t message_count_ = 0;
  uint64_t start_time_ns_ = 0;
  uint64_t end_time_ns_ = 0;
  std::vector<McapTopic> topics_;
  std::map<uint16_t, idx_t> channels_;
  mutable std::vector<McapVideoTrack> video_tracks_;
  std::vector<McapTrack<McapImuSample>> imu_tracks_;
  std::vector<McapTrack<McapImageSample>> image_tracks_;
  std::vector<McapTrack<McapCameraInfoSample>> camera_info_tracks_;
  std::vector<McapTrack<McapCompressedImageSample>> compressed_image_tracks_;
  std::vector<McapTrack<McapPoseSample>> pose_tracks_;
  mutable std::map<std::pair<idx_t, uint32_t>, std::vector<McapVideoGop>> gops_;
};

}
