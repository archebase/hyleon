#include "stereo_loader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include "cache_eviction.hpp"
#include "object_cache_generation.hpp"
#include "scalar_function_factory.hpp"

#include "camera_geometry.hpp"
#include "image_decode.hpp"
#include "physical_ai_types.hpp"
#include "stereo_rectify.hpp"

#include "duckdb.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <cmath>

#include <stdexcept>
#include <utility>

namespace duckdb {
namespace {

constexpr std::size_t kRectificationCacheEntries = 8;

LogicalType StereoPairType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("left_rect", physical_ai::ImageType());
  fields.emplace_back("right_rect", physical_ai::ImageType());
  return LogicalType::STRUCT(std::move(fields));
}

void FillArray(std::span<const double> values, std::span<double> targets, const char* what) {
  if (values.size() > targets.size()) {
    throw InvalidInputException("%s carries %llu doubles, at most %llu fit", what, values.size(),
                                targets.size());
  }
  for (idx_t index = 0; index < values.size(); index++) {
    targets[index] = values[index];
  }
}

void RequirePositiveFocal(std::span<const double, 9> K, const char* what) {
  if (!(K[0] > 0.0)) {
    throw InvalidInputException("%s focal length must be positive, %f given", what, K[0]);
  }
  if (!(K[4] > 0.0)) {
    throw InvalidInputException("%s focal length must be positive, %f given", what, K[4]);
  }
}

void RequireInvertibleBlock(std::span<const double, 9> block, const char* what) {
  const double determinant = stereo::Det3(block);
  if (!std::isfinite(determinant) || determinant == 0.0) {
    throw InvalidInputException("%s must be invertible, its 3x3 block is singular", what);
  }
}

void RequireInvertibleProjection(const vector<double>& p, const char* what) {
  RequireInvertibleBlock(physical_ai::ProjectionBlock(p).values, what);
}

stereo::DistortionModel ParseDistortionModel(const string& model) {
  if (model == "fisheye" || model == "equidistant") {
    return stereo::DistortionModel::FISHEYE;
  }
  if (model == "pinhole" || model == "radtan") {
    return stereo::DistortionModel::RADTAN;
  }
  throw InvalidInputException(
      "unsupported distortion model '%s', expected one of 'pinhole', 'radtan', 'fisheye', "
      "'equidistant'",
      model);
}

idx_t DistortionLength(stereo::DistortionModel model) {
  return model == stereo::DistortionModel::FISHEYE ? 4 : 5;
}

struct CalibrationInputs {
  std::array<double, 9> K1{};
  std::array<double, 9> K2{};
  std::array<double, 5> D1{};
  std::array<double, 5> D2{};
  std::array<double, 12> P1{};
  std::array<double, 12> P2{};
  stereo::DistortionModel model{};
};

CalibrationInputs ReadCalibrationInputs(DataChunk& args, idx_t row) {
  const auto left_camera = physical_ai::ReadCameraInfo(args, 2, row);
  const auto right_camera = physical_ai::ReadCameraInfo(args, 3, row);

  string model;
  if (args.ColumnCount() > 4 && !physical_ai::RowIsNull(args, 4, row)) {
    model = physical_ai::ReadString(args, 4, row);
  }

  const auto distortion_model = ParseDistortionModel(model);
  const auto distortion_length = DistortionLength(distortion_model);
  CalibrationInputs inputs;
  FillArray(physical_ai::RequireCameraIntrinsics(left_camera.k, "left camera k").Span(), inputs.K1,
            "left camera k");
  FillArray(physical_ai::RequireCameraIntrinsics(right_camera.k, "right camera k").Span(),
            inputs.K2, "right camera k");
  if (!left_camera.d.empty()) {
    physical_ai::RequireDoubleCount(left_camera.d.size(), distortion_length, "left camera d");
    FillArray(left_camera.d, inputs.D1, "left camera d");
  }
  if (!right_camera.d.empty()) {
    physical_ai::RequireDoubleCount(right_camera.d.size(), distortion_length, "right camera d");
    FillArray(right_camera.d, inputs.D2, "right camera d");
  }
  if (left_camera.p.size() != 12 || right_camera.p.size() != 12) {
    throw InvalidInputException("p must carry 12 doubles on both cameras, got %llu and %llu",
                                left_camera.p.size(), right_camera.p.size());
  }
  FillArray(left_camera.p, inputs.P1, "left camera p");
  FillArray(right_camera.p, inputs.P2, "right camera p");

  physical_ai::RequireFiniteValues(inputs.K1, "left camera k");
  physical_ai::RequireFiniteValues(inputs.K2, "right camera k");
  physical_ai::RequireFiniteValues(std::span(inputs.D1).first(distortion_length), "left camera d");
  physical_ai::RequireFiniteValues(std::span(inputs.D2).first(distortion_length), "right camera d");
  physical_ai::RequireFiniteValues(left_camera.p, "left camera p");
  physical_ai::RequireFiniteValues(right_camera.p, "right camera p");
  RequirePositiveFocal(inputs.K1, "left camera k");
  RequirePositiveFocal(inputs.K2, "right camera k");
  RequireInvertibleBlock(inputs.K1, "left camera k");
  RequireInvertibleBlock(inputs.K2, "right camera k");
  RequireInvertibleProjection(left_camera.p, "left camera p");
  RequireInvertibleProjection(right_camera.p, "right camera p");
  inputs.model = distortion_model;
  return inputs;
}

struct RectificationKey {
  std::array<double, 9> K1{};
  std::array<double, 9> K2{};
  std::array<double, 5> D1{};
  std::array<double, 5> D2{};
  std::array<double, 12> P1{};
  std::array<double, 12> P2{};
  int32_t width = 0;
  int32_t height = 0;
  stereo::DistortionModel model{};

  bool operator==(const RectificationKey& other) const {
    return K1 == other.K1 && K2 == other.K2 && D1 == other.D1 && D2 == other.D2 && P1 == other.P1 &&
           P2 == other.P2 && width == other.width && height == other.height && model == other.model;
  }
};

struct RectificationKeyHash {
  std::size_t operator()(const RectificationKey& key) const {
    std::size_t hash = key.width;
    hash = hash * 31U + static_cast<std::size_t>(key.height);
    hash = hash * 31U + static_cast<std::size_t>(key.model);
    for (const auto value : key.K1) {
      hash = hash * 31U + std::hash<double>{}(value);
    }
    for (const auto value : key.K2) {
      hash = hash * 31U + std::hash<double>{}(value);
    }
    for (const auto value : key.D1) {
      hash = hash * 31U + std::hash<double>{}(value);
    }
    for (const auto value : key.D2) {
      hash = hash * 31U + std::hash<double>{}(value);
    }
    for (const auto value : key.P1) {
      hash = hash * 31U + std::hash<double>{}(value);
    }
    for (const auto value : key.P2) {
      hash = hash * 31U + std::hash<double>{}(value);
    }
    return hash;
  }
};

RectificationKey MakeRectificationKey(const CalibrationInputs& inputs, int32_t width,
                                      int32_t height) {
  RectificationKey key;
  key.K1 = inputs.K1;
  key.K2 = inputs.K2;
  key.D1 = inputs.D1;
  key.D2 = inputs.D2;
  key.P1 = inputs.P1;
  key.P2 = inputs.P2;
  key.width = width;
  key.height = height;
  key.model = inputs.model;
  return key;
}

struct RectificationGroup {
  stereo::RectificationMaps left;
  stereo::RectificationMaps right;
};

using RectificationGroupPtr = std::shared_ptr<const RectificationGroup>;

struct RectificationGroupEntry {
  RectificationGroupPtr group;
  std::list<RectificationKey>::iterator order;
};

using RectificationCache =
    std::unordered_map<RectificationKey, RectificationGroupEntry, RectificationKeyHash>;

struct RectificationGroupCache {
  std::mutex mutex;
  RectificationCache entries;
  std::list<RectificationKey> order;
};

RectificationGroupCache& CachedRectificationGroups() {
  static RectificationGroupCache cache;
  return cache;
}

std::size_t GroupBytes(const RectificationGroup& group) {
  return (group.left.x.capacity() + group.left.y.capacity() + group.right.x.capacity() +
          group.right.y.capacity()) *
         sizeof(float);
}

RectificationGroup BuildRectificationGroup(const CalibrationInputs& inputs, int32_t width,
                                           int32_t height) {
  const auto size = stereo::MakeStereoSize(width, height);
  RectificationGroup group;
  try {
    const auto pose =
        stereo::RelativePoseFromProjection(std::span<const double, 12>(inputs.P1.data(), 12),
                                           std::span<const double, 12>(inputs.P2.data(), 12));
    const auto rect = stereo::StereoRectifyPinhole(inputs.K1, inputs.K2, pose.R, pose.T, size);
    stereo::InitUndistortRectifyMap({inputs.K1, inputs.D1, rect.R1, rect.P1}, size, group.left,
                                    inputs.model);
    stereo::InitUndistortRectifyMap({inputs.K2, inputs.D2, rect.R2, rect.P2}, size, group.right,
                                    inputs.model);
  } catch (const std::invalid_argument& error) {
    throw InvalidInputException("%s", error.what());
  }
  return group;
}

RectificationGroupPtr RectificationGroupFor(const CalibrationInputs& inputs, int32_t width,
                                            int32_t height) {
  const auto key = MakeRectificationKey(inputs, width, height);
  auto& cache = CachedRectificationGroups();
  const std::lock_guard<std::mutex> guard(cache.mutex);
  const auto entry = cache.entries.find(key);
  if (entry != cache.entries.end()) {
    cache.order.splice(cache.order.end(), cache.order, entry->second.order);
    return entry->second.group;
  }
  auto group =
      std::make_shared<const RectificationGroup>(BuildRectificationGroup(inputs, width, height));
  cache.order.push_back(key);
  const auto inserted = cache.entries.emplace(
      key, RectificationGroupEntry{std::move(group), std::prev(cache.order.end())});
  std::size_t held_bytes = 0;
  for (const auto& kept : cache.entries) {
    held_bytes += GroupBytes(*kept.second.group);
  }
  const auto evicted = physical_ai::CacheEvictionCount(
      {kRectificationCacheEntries, physical_ai::kUnboundedBytes, held_bytes, cache.order.size()});
  for (std::size_t index = 0; index < evicted; index++) {
    cache.entries.erase(cache.order.front());
    cache.order.pop_front();
  }
  return inserted.first->second.group;
}

void RemapInto(const physical_ai::GrayPlaneView& plane, stereo::StereoSize size,
               const stereo::RectificationMaps& maps, string& output) {
  const auto plane_bytes = static_cast<size_t>(size.width) * static_cast<size_t>(size.height);
  if (plane.size < plane_bytes) {
    throw InvalidInputException("the IMAGE declares %d x %d but its gray plane carries %llu bytes",
                                size.width, size.height, plane.size);
  }
  output.resize(plane_bytes);
  stereo::Remap(const_data_ptr_cast(plane.data), size, maps, data_ptr_cast(output.data()), size);
}

void RectifyRow(const CalibrationInputs& calibration, const physical_ai::ImageValue& left,
                const physical_ai::ImageValue& right, physical_ai::ImageValue& left_image,
                physical_ai::ImageValue& right_image) {
  physical_ai::ImageShapeOf(left, "the left IMAGE");
  physical_ai::RequireSameImageShape(left, right, "both frames");
  const auto group = RectificationGroupFor(calibration, left.width, left.height);
  const auto left_plane = physical_ai::DecodeImageToGrayView(left);
  const auto right_plane = physical_ai::DecodeImageToGrayView(right);
  const auto size = stereo::MakeStereoSize(left.width, left.height);
  RemapInto(left_plane, size, group->left, left_image.data);
  RemapInto(right_plane, size, group->right, right_image.data);

  left_image.width = left.width;
  left_image.height = left.height;
  left_image.step = left.width;
  left_image.encoding = "gray8";
  left_image.is_bigendian = false;

  right_image.width = right.width;
  right_image.height = right.height;
  right_image.step = right.width;
  right_image.encoding = "gray8";
  right_image.is_bigendian = false;
}

void StereoRectifyScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  auto& rectified = StructVector::GetEntries(result);
  physical_ai::ForEachNonNullScalarRow(args, 4, result, [&](idx_t row) {
    const auto left = physical_ai::ReadImage(args, 0, row);
    const auto right = physical_ai::ReadImage(args, 1, row);
    const auto calibration = ReadCalibrationInputs(args, row);
    physical_ai::ImageValue left_image;
    physical_ai::ImageValue right_image;
    RectifyRow(calibration, left, right, left_image, right_image);
    physical_ai::WriteImage(rectified[0], row, left_image);
    physical_ai::WriteImage(rectified[1], row, right_image);
  });
}

}

void LoadStereo(ExtensionLoader& loader) {
  loader.RegisterFunction(physical_ai::MakeScalarFunction(
      "stereo_rectify",
      {physical_ai::ImageType(), physical_ai::ImageType(), physical_ai::CameraInfoType(),
       physical_ai::CameraInfoType(), LogicalType::VARCHAR},
      StereoPairType(), StereoRectifyScalar));
}

}
