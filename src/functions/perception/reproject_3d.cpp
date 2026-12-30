#include "duckdb/hyleon/functions/perception/reproject_3d.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/media/camera_geometry.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::perception {

namespace {

void Rotate(std::span<const double, 4> q, std::span<const double, 3> point,
            std::span<double, 3> out) {
  const auto qx = q[0];
  const auto qy = q[1];
  const auto qz = q[2];
  const auto qw = q[3];
  const auto tx = 2.0 * (qy * point[2] - qz * point[1]);
  const auto ty = 2.0 * (qz * point[0] - qx * point[2]);
  const auto tz = 2.0 * (qx * point[1] - qy * point[0]);
  out[0] = point[0] + qw * tx + (qy * tz - qz * ty);
  out[1] = point[1] + qw * ty + (qz * tx - qx * tz);
  out[2] = point[2] + qw * tz + (qx * ty - qy * tx);
}

}

std::vector<DepthPoint> ReprojectImageTo3D(const ImageValue& depth, const CameraInfoValue& camera,
                                           const PoseValue& pose) {
  const auto view = RequireMono16Image(depth, "depth", depth.encoding.c_str());
  const auto intrinsics = ReadPinholeIntrinsics(camera.k);
  RequireFiniteValue(intrinsics.focal_x, "camera focal length");
  RequireFiniteValue(intrinsics.focal_y, "camera focal length");
  RequireFiniteValue(intrinsics.center_x, "camera principal point");
  RequireFiniteValue(intrinsics.center_y, "camera principal point");
  if (intrinsics.focal_x == 0 || intrinsics.focal_y == 0) {
    throw InvalidInputException("camera focal length must not be zero");
  }

  RequireFiniteValue(pose.position[0], "pose position");
  RequireFiniteValue(pose.position[1], "pose position");
  RequireFiniteValue(pose.position[2], "pose position");
  RequireFiniteValue(pose.orientation[0], "pose orientation");
  RequireFiniteValue(pose.orientation[1], "pose orientation");
  RequireFiniteValue(pose.orientation[2], "pose orientation");
  RequireFiniteValue(pose.orientation[3], "pose orientation");
  const auto norm = std::hypot(std::hypot(pose.orientation[0], pose.orientation[1]),
                               std::hypot(pose.orientation[2], pose.orientation[3]));
  if (!std::isfinite(norm) || norm <= 0) {
    throw InvalidInputException("pose orientation must have a non-zero finite norm");
  }
  const std::array<double, 4> unit_orientation = {
      pose.orientation[0] / norm, pose.orientation[1] / norm, pose.orientation[2] / norm,
      pose.orientation[3] / norm};

  std::vector<DepthPoint> points;
  points.reserve(view.Count());
  for (int32_t row = 0; row < depth.height; row++) {
    for (int32_t column = 0; column < depth.width; column++) {
      const auto sample = view.Sample(row, column);
      if (sample == 0) {
        continue;
      }
      const auto metres = static_cast<double>(sample) / 1000.0;
      std::array<double, 3> in_camera{};
      in_camera[0] =
          (static_cast<double>(column) - intrinsics.center_x) * metres / intrinsics.focal_x;
      in_camera[1] = (static_cast<double>(row) - intrinsics.center_y) * metres / intrinsics.focal_y;
      in_camera[2] = metres;

      std::array<double, 3> rotated{};
      Rotate(unit_orientation, in_camera, rotated);
      DepthPoint point;
      point.x = rotated[0] + pose.position[0];
      point.y = rotated[1] + pose.position[1];
      point.z = rotated[2] + pose.position[2];
      point.depth_mm = static_cast<int64_t>(sample);
      points.push_back(point);
    }
  }
  return points;
}

}
