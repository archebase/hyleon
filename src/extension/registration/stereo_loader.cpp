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
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"
#include "duckdb/hyleon/storage/cache_eviction.hpp"
#include "duckdb/hyleon/storage/object_cache_generation.hpp"

#include "duckdb/hyleon/functions/image/image_decode.hpp"
#include "duckdb/hyleon/functions/stereo/stereo_rectify.hpp"
#include "duckdb/hyleon/media/camera_geometry.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <cmath>

#include <stdexcept>
#include <utility>
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::image {}
using namespace duckdb::hyleon::functions::image;
namespace duckdb::hyleon::functions::stereo {}
using namespace duckdb::hyleon::functions::stereo;
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension::registration {
namespace {

constexpr std::size_t kRectificationCacheEntries = 8;

LogicalType StereoPairType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("left_rect", duckdb::hyleon::types::ImageType());
  fields.emplace_back("right_rect", duckdb::hyleon::types::ImageType());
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
  const double determinant = duckdb::hyleon::functions::stereo::Det3(block);
  if (!std::isfinite(determinant) || determinant == 0.0) {
    throw InvalidInputException("%s must be invertible, its 3x3 block is singular", what);
  }
}

void RequireInvertibleProjection(const vector<double>& p, const char* what) {
  RequireInvertibleBlock(duckdb::hyleon::media::ProjectionBlock(p).values, what);
}

duckdb::hyleon::functions::stereo::DistortionModel ParseDistortionModel(const string& model) {
  if (model == "fisheye" || model == "equidistant") {
    return duckdb::hyleon::functions::stereo::DistortionModel::FISHEYE;
  }
  if (model == "pinhole" || model == "radtan") {
    return duckdb::hyleon::functions::stereo::DistortionModel::RADTAN;
  }
  throw InvalidInputException(
      "unsupported distortion model '%s', expected one of 'pinhole', 'radtan', 'fisheye', "
      "'equidistant'",
      model);
}

idx_t DistortionLength(duckdb::hyleon::functions::stereo::DistortionModel model) {
  return model == duckdb::hyleon::functions::stereo::DistortionModel::FISHEYE ? 4 : 5;
}

struct CalibrationInputs {
  std::array<double, 9> K1{};
  std::array<double, 9> K2{};
  std::array<double, 5> D1{};
  std::array<double, 5> D2{};
  std::array<double, 12> P1{};
  std::array<double, 12> P2{};
  duckdb::hyleon::functions::stereo::DistortionModel model{};
};

CalibrationInputs ReadCalibrationInputs(DataChunk& args, idx_t row) {
  const auto left_camera = duckdb::hyleon::types::ReadCameraInfo(args, 2, row);
  const auto right_camera = duckdb::hyleon::types::ReadCameraInfo(args, 3, row);

  string model;
  if (args.ColumnCount() > 4 && !duckdb::hyleon::types::RowIsNull(args, 4, row)) {
    model = duckdb::hyleon::types::ReadString(args, 4, row);
  }

  const auto distortion_model = ParseDistortionModel(model);
  const auto distortion_length = DistortionLength(distortion_model);
  CalibrationInputs inputs;
  FillArray(duckdb::hyleon::media::RequireCameraIntrinsics(left_camera.k, "left camera k").Span(),
            inputs.K1, "left camera k");
  FillArray(duckdb::hyleon::media::RequireCameraIntrinsics(right_camera.k, "right camera k").Span(),
            inputs.K2, "right camera k");
  if (!left_camera.d.empty()) {
    duckdb::hyleon::types::RequireDoubleCount(left_camera.d.size(), distortion_length,
                                              "left camera d");
    FillArray(left_camera.d, inputs.D1, "left camera d");
  }
  if (!right_camera.d.empty()) {
    duckdb::hyleon::types::RequireDoubleCount(right_camera.d.size(), distortion_length,
                                              "right camera d");
    FillArray(right_camera.d, inputs.D2, "right camera d");
  }
  if (left_camera.p.size() != 12 || right_camera.p.size() != 12) {
    throw InvalidInputException("p must carry 12 doubles on both cameras, got %llu and %llu",
                                left_camera.p.size(), right_camera.p.size());
  }
  FillArray(left_camera.p, inputs.P1, "left camera p");
  FillArray(right_camera.p, inputs.P2, "right camera p");

  duckdb::hyleon::media::RequireFiniteValues(inputs.K1, "left camera k");
  duckdb::hyleon::media::RequireFiniteValues(inputs.K2, "right camera k");
  duckdb::hyleon::media::RequireFiniteValues(std::span(inputs.D1).first(distortion_length),
                                             "left camera d");
  duckdb::hyleon::media::RequireFiniteValues(std::span(inputs.D2).first(distortion_length),
                                             "right camera d");
  duckdb::hyleon::media::RequireFiniteValues(left_camera.p, "left camera p");
  duckdb::hyleon::media::RequireFiniteValues(right_camera.p, "right camera p");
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
  duckdb::hyleon::functions::stereo::DistortionModel model{};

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
  duckdb::hyleon::functions::stereo::RectificationMaps left;
  duckdb::hyleon::functions::stereo::RectificationMaps right;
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
  const auto size = duckdb::hyleon::functions::stereo::MakeStereoSize(width, height);
  RectificationGroup group;
  try {
    const auto pose = duckdb::hyleon::functions::stereo::RelativePoseFromProjection(
        std::span<const double, 12>(inputs.P1.data(), 12),
        std::span<const double, 12>(inputs.P2.data(), 12));
    const auto rect = duckdb::hyleon::functions::stereo::StereoRectifyPinhole(inputs.K1, inputs.K2,
                                                                              pose.R, pose.T, size);
    duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
        {inputs.K1, inputs.D1, rect.R1, rect.P1}, size, group.left, inputs.model);
    duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
        {inputs.K2, inputs.D2, rect.R2, rect.P2}, size, group.right, inputs.model);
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
  const auto evicted = duckdb::hyleon::storage::CacheEvictionCount(
      {kRectificationCacheEntries, duckdb::hyleon::storage::kUnboundedBytes, held_bytes,
       cache.order.size()});
  for (std::size_t index = 0; index < evicted; index++) {
    cache.entries.erase(cache.order.front());
    cache.order.pop_front();
  }
  return inserted.first->second.group;
}

void RemapInto(const duckdb::hyleon::functions::image::GrayPlaneView& plane,
               duckdb::hyleon::functions::stereo::StereoSize size,
               const duckdb::hyleon::functions::stereo::RectificationMaps& maps, string& output) {
  const auto plane_bytes = static_cast<size_t>(size.width) * static_cast<size_t>(size.height);
  if (plane.size < plane_bytes) {
    throw InvalidInputException("the IMAGE declares %d x %d but its gray plane carries %llu bytes",
                                size.width, size.height, plane.size);
  }
  output.resize(plane_bytes);
  duckdb::hyleon::functions::stereo::Remap(const_data_ptr_cast(plane.data), size, maps,
                                           data_ptr_cast(output.data()), size);
}

void RectifyRow(const CalibrationInputs& calibration, const duckdb::hyleon::types::ImageValue& left,
                const duckdb::hyleon::types::ImageValue& right,
                duckdb::hyleon::types::ImageValue& left_image,
                duckdb::hyleon::types::ImageValue& right_image) {
  duckdb::hyleon::media::ImageShapeOf(left, "the left IMAGE");
  duckdb::hyleon::media::RequireSameImageShape(left, right, "both frames");
  const auto group = RectificationGroupFor(calibration, left.width, left.height);
  const auto left_plane = duckdb::hyleon::functions::image::DecodeImageToGrayView(left);
  const auto right_plane = duckdb::hyleon::functions::image::DecodeImageToGrayView(right);
  const auto size = duckdb::hyleon::functions::stereo::MakeStereoSize(left.width, left.height);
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
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 4, result, [&](idx_t row) {
    const auto left = duckdb::hyleon::types::ReadImage(args, 0, row);
    const auto right = duckdb::hyleon::types::ReadImage(args, 1, row);
    const auto calibration = ReadCalibrationInputs(args, row);
    duckdb::hyleon::types::ImageValue left_image;
    duckdb::hyleon::types::ImageValue right_image;
    RectifyRow(calibration, left, right, left_image, right_image);
    duckdb::hyleon::types::WriteImage(rectified[0], row, left_image);
    duckdb::hyleon::types::WriteImage(rectified[1], row, right_image);
  });
}

}

void RegisterStereo(ExtensionLoader& loader) {
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "stereo_rectify",
      {duckdb::hyleon::types::ImageType(), duckdb::hyleon::types::ImageType(),
       duckdb::hyleon::types::CameraInfoType(), duckdb::hyleon::types::CameraInfoType(),
       LogicalType::VARCHAR},
      StereoPairType(), StereoRectifyScalar));
}

}
