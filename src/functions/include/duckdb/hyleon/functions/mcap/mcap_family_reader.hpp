#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/hyleon/functions/mcap/mcap_channel_plan.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_episode.hpp"

namespace duckdb::hyleon::functions::mcap {

enum class SampleFamily : uint8_t { Image, CameraInfo, CompressedImage, Pose };

struct SampleTopic {
  SampleFamily family = SampleFamily::Image;
  bool pose_array = false;
};

bool FamilyOf(const McapTopic& topic, SampleTopic& out);

bool IsVideoTopic(const McapTopic& topic);
bool IsImuTopic(const McapTopic& topic);

bool FamilyWants(McapFamily family, const McapTopic& topic);

class McapFamilyReader {
public:
  McapFamilyReader(LanceObjectLocation location, std::shared_ptr<const McapSummary> summary,
                   McapFamily family, McapTimeWindow window = {});

  bool LoadNextChunk();

  void ConsumeWholeFileEntry(const McapWholeFileRecord& entry);

  [[nodiscard]] const std::vector<McapTrack<McapImuSample>>& ImuTracks() const {
    return imu_tracks_;
  }
  [[nodiscard]] const std::vector<McapTrack<McapImageSample>>& ImageTracks() const {
    return image_tracks_;
  }
  [[nodiscard]] const std::vector<McapTrack<McapCameraInfoSample>>& CameraInfoTracks() const {
    return camera_info_tracks_;
  }
  [[nodiscard]] const std::vector<McapTrack<McapCompressedImageSample>>& CompressedImageTracks()
      const {
    return compressed_image_tracks_;
  }
  [[nodiscard]] const std::vector<McapTrack<McapPoseSample>>& PoseTracks() const {
    return pose_tracks_;
  }

private:
  [[nodiscard]] bool InWindow(uint64_t log_time_ns) const;
  void ClearTracks();
  [[nodiscard]] bool HasSamples() const;
  void DecodeMessage(const McapRecord& record, idx_t topic_index);
  void DecodeSample(const McapTopic& topic, const McapMessageView& message);
  void ReadWholeFile();

  LanceObjectLocation location_;
  std::shared_ptr<const McapSummary> summary_;
  McapTimeWindow window_;
  McapChannelPlan plan_;
  McapFamily family_;
  std::optional<McapChunkWindowCursor> cursor_;
  bool whole_file_read_ = false;
  std::vector<McapTopic> topics_;
  std::vector<McapTopic> whole_file_topics_;
  std::vector<McapTrack<McapImuSample>> imu_tracks_;
  std::vector<McapTrack<McapImageSample>> image_tracks_;
  std::vector<McapTrack<McapCameraInfoSample>> camera_info_tracks_;
  std::vector<McapTrack<McapCompressedImageSample>> compressed_image_tracks_;
  std::vector<McapTrack<McapPoseSample>> pose_tracks_;
};

}
