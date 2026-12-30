#include "duckdb/hyleon/functions/perception/perception_math.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/media/camera_geometry.hpp"

#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::perception {

ImageValue DepthFromDisparity(const ImageValue& disparity, double focal, double baseline_m) {
  RequireFiniteValue(focal, "focal");
  RequireFiniteValue(baseline_m, "baseline");
  if (focal <= 0) {
    throw InvalidInputException("focal must be positive, %f given", focal);
  }
  if (baseline_m <= 0) {
    throw InvalidInputException("baseline must be positive, %f given", baseline_m);
  }
  const auto view = RequireMono16Image(disparity, "disparity", disparity.encoding.c_str());

  auto depth = MakeMono16Image(disparity.width, disparity.height, view.Count() * 2);
  for (idx_t index = 0; index < view.Count(); index++) {
    uint16_t millimetres = 0;
    const auto sample = view.Sample(index);
    if (sample > 0) {
      const auto metres = focal * baseline_m / static_cast<double>(sample);
      const auto rounded = std::round(metres * 1000.0);
      if (rounded >= 65535.0) {
        millimetres = 65535;
      } else if (rounded > 0.0) {
        millimetres = static_cast<uint16_t>(rounded);
      }
    }
    ::hyleon::common::bytes::WriteU16At(depth.data.data(), static_cast<size_t>(index) * 2,
                                        millimetres);
  }
  return depth;
}

DepthValidStatsValue DepthValidStats(const ImageValue& depth, int64_t min_mm, int64_t max_mm) {
  if (min_mm < 0 || max_mm <= min_mm) {
    throw InvalidInputException("the range must be 0 <= min < max, got %lld and %lld", min_mm,
                                max_mm);
  }
  const auto view = RequireMono16Image(depth, "depth", depth.encoding.c_str());
  const auto count = view.Count();
  if (count == 0) {
    throw InvalidInputException("depth must carry at least one pixel");
  }
  const auto discontinuity = static_cast<double>(max_mm - min_mm) * 0.05;

  idx_t zeros = 0;
  idx_t valid = 0;
  idx_t edges = 0;
  for (idx_t index = 0; index < count; index++) {
    const auto sample = view.Sample(index);
    const auto value = static_cast<int64_t>(sample);
    if (sample == 0) {
      zeros++;
      continue;
    }
    if (value < min_mm || value > max_mm) {
      continue;
    }
    valid++;
    const bool first_in_row = index % static_cast<idx_t>(depth.width) == 0;
    const auto neighbour = first_in_row ? 0 : static_cast<int64_t>(view.Sample(index - 1));
    if (neighbour == 0 || std::abs(static_cast<double>(value - neighbour)) > discontinuity) {
      edges++;
    }
  }

  DepthValidStatsValue stats;
  const auto total = static_cast<double>(count);
  stats.zero_ratio = static_cast<double>(zeros) / total;
  stats.valid_ratio = static_cast<double>(valid) / total;
  stats.edge_density = valid == 0 ? 0.0 : static_cast<double>(edges) / static_cast<double>(valid);
  return stats;
}

double CameraReprojectionError(const std::vector<double>& kp2d, const std::vector<double>& kp3d,
                               const CameraInfoValue& camera) {
  if (kp3d.size() % 3 != 0) {
    throw InvalidInputException("kp3d must carry 3 coordinates per point, %llu given", kp3d.size());
  }
  if (kp2d.size() != kp3d.size() / 3 * 2) {
    throw InvalidInputException(
        "kp2d must carry 2 coordinates per point, %llu given for %llu points", kp2d.size(),
        kp3d.size() / 3);
  }
  const auto intrinsics = ReadPinholeIntrinsics(camera.k);
  const auto points = kp3d.size() / 3;
  if (points == 0) {
    throw InvalidInputException("there is no keypoint to reproject");
  }

  double sum = 0;
  idx_t counted = 0;
  for (idx_t point = 0; point < points; point++) {
    const auto x = kp3d[point * 3];
    const auto y = kp3d[point * 3 + 1];
    const auto z = kp3d[point * 3 + 2];
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || z == 0) {
      continue;
    }
    const auto u = intrinsics.focal_x * x / z + intrinsics.center_x;
    const auto v = intrinsics.focal_y * y / z + intrinsics.center_y;
    const auto dx = u - kp2d[point * 2];
    const auto dy = v - kp2d[point * 2 + 1];
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
      continue;
    }
    sum += dx * dx + dy * dy;
    counted++;
  }
  if (counted == 0) {
    throw InvalidInputException("no keypoint could be reprojected");
  }
  return std::sqrt(sum / static_cast<double>(counted));
}

}
