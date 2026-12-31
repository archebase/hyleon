#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>

namespace hyleon::sql {
using namespace ::duckdb;

struct McapVideoFraming {
  std::string prefix;
  std::string suffix;
};

struct McapCompressedVideo {
  bool has_timestamp = false;
  int64_t timestamp_ns = 0;
  std::string_view frame_id;
  std::string_view data;
  std::string_view format;
};

struct McapCdrImage {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t step = 0;
  bool is_bigendian = false;
  std::string_view frame_id;
  std::string_view encoding;
  std::string_view data;
};

constexpr size_t kMcapDistortionMax = 8;

struct McapCdrCameraInfo {
  uint32_t width = 0;
  uint32_t height = 0;
  std::string_view frame_id;
  std::string_view distortion_model;
  size_t distortion_count = 0;
  std::array<double, kMcapDistortionMax> distortion{};
  std::array<double, 9> k{};
  std::array<double, 9> r{};
  std::array<double, 12> p{};
};

struct McapCdrCompressedImage {
  std::string_view frame_id;
  std::string_view format;
  std::string_view data;
};

struct McapCdrImu {
  std::array<double, 4> orientation{};
  std::array<double, 9> orientation_covariance{};
  std::array<double, 3> angular_velocity{};
  std::array<double, 9> angular_velocity_covariance{};
  std::array<double, 3> linear_acceleration{};
  std::array<double, 9> linear_acceleration_covariance{};
};

using McapPoseSink =
    std::function<void(uint32_t element_index, const std::array<double, 3>& position,
                       const std::array<double, 4>& orientation)>;

McapCompressedVideo DecodeCompressedVideo(std::string_view payload);
McapVideoFraming SplitCompressedVideo(std::string_view payload);

struct McapCompressedVideoFields {
  std::string_view format;
  std::string_view data;
};

std::string EncodeCompressedVideo(const McapCompressedVideoFields& video);
std::string EncodeCompressedVideo(const McapCompressedVideoFields& video, int64_t timestamp_ns,
                                  std::string_view frame_id);
McapCdrImage DecodeImage(std::string_view payload);
McapCdrCameraInfo DecodeCameraInfo(std::string_view payload);
McapCdrCompressedImage DecodeCompressedImage(std::string_view payload);
McapCdrImu DecodeImu(std::string_view payload);
void DecodePoseStamped(std::string_view payload, const McapPoseSink& sink);
void DecodePoseArray(std::string_view payload, const McapPoseSink& sink);

}
