#include "duckdb/hyleon/functions/perception/reproject_3d.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>

#include "catch.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/testing/image_fixture.hpp"
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::testing;

namespace duckdb::hyleon::functions::perception {
namespace {

using ::hyleon::testing::ImageFrame;
using ::hyleon::testing::Mono16Frame;

auto DepthRow(const uint16_t* samples, int32_t width) {
  return Mono16Frame(width, 1, width * 2,
                     std::span<const uint16_t>(samples, static_cast<size_t>(width)));
}

CameraInfoValue Camera(double focal, double cx, double cy) {
  CameraInfoValue info;
  info.k = {focal, 0.0, cx, 0.0, focal, cy, 0.0, 0.0, 1.0};
  return info;
}

PoseValue IdentityPose() {
  PoseValue pose;
  pose.orientation[3] = 1.0;
  return pose;
}

}

TEST_CASE("a measured pixel becomes a point in front of the camera", "[reproject_3d]") {
  const std::array<uint16_t, 2> samples = {1000, 2000};
  const auto camera = Camera(100.0, 0.0, 0.0);
  const auto points = ReprojectImageTo3D(DepthRow(samples.data(), 2), camera, IdentityPose());
  REQUIRE((points.size() == 2));
  REQUIRE((std::abs(points[0].x - 0.0) < 1e-12));
  REQUIRE((std::abs(points[0].z - 1.0) < 1e-12));
  REQUIRE((points[0].depth_mm == 1000));
  REQUIRE((std::abs(points[1].x - 0.02) < 1e-12));
  REQUIRE((std::abs(points[1].z - 2.0) < 1e-12));
}

TEST_CASE("a pixel without a measurement is skipped", "[reproject_3d]") {
  const std::array<uint16_t, 2> samples = {0, 1500};
  const auto points =
      ReprojectImageTo3D(DepthRow(samples.data(), 2), Camera(100.0, 0.0, 0.0), IdentityPose());
  REQUIRE((points.size() == 1));
  REQUIRE((points[0].depth_mm == 1500));
}

TEST_CASE("the pose moves the point into its own frame", "[reproject_3d]") {
  const std::array<uint16_t, 1> samples = {1000};
  auto pose = IdentityPose();
  pose.position[0] = 1.0;
  pose.position[1] = 2.0;
  pose.position[2] = 3.0;
  const auto points =
      ReprojectImageTo3D(DepthRow(samples.data(), 1), Camera(100.0, 0.0, 0.0), pose);
  REQUIRE((std::abs(points[0].x - 1.0) < 1e-12));
  REQUIRE((std::abs(points[0].y - 2.0) < 1e-12));
  REQUIRE((std::abs(points[0].z - 4.0) < 1e-12));
}

TEST_CASE("a quarter turn about z takes x to y", "[reproject_3d]") {
  const std::array<uint16_t, 2> samples = {1000, 2000};
  auto pose = IdentityPose();
  const auto half_angle = std::numbers::pi / 4.0;
  pose.orientation[2] = std::sin(half_angle);
  pose.orientation[3] = std::cos(half_angle);
  const auto points =
      ReprojectImageTo3D(DepthRow(samples.data(), 2), Camera(100.0, 0.0, 0.0), pose);
  REQUIRE((std::abs(points[1].x) < 1e-12));
  REQUIRE((std::abs(points[1].y - 0.02) < 1e-12));
  REQUIRE((std::abs(points[1].z - 2.0) < 1e-12));
}

TEST_CASE("a padded depth frame drops its row tails", "[reproject_3d]") {
  const std::array<uint16_t, 4> samples = {1000, 0, 2000, 3000};
  const auto depth = Mono16Frame(2, 2, 6, samples, 'p');

  const auto points = ReprojectImageTo3D(depth, Camera(100.0, 0.0, 0.0), IdentityPose());
  REQUIRE((points.size() == 3));
  REQUIRE((points[0].depth_mm == 1000));
  REQUIRE((points[1].depth_mm == 2000));
  REQUIRE((std::abs(points[1].y - 0.02) < 1e-12));
  REQUIRE((points[2].depth_mm == 3000));
}

TEST_CASE("a big-endian depth frame is read in host order", "[reproject_3d]") {
  auto depth = ImageFrame(2, 1, 4, "mono16", string("\x03\xE8\x07\xD0", 4));
  depth.is_bigendian = true;

  const auto points = ReprojectImageTo3D(depth, Camera(100.0, 0.0, 0.0), IdentityPose());
  REQUIRE((points.size() == 2));
  REQUIRE((points[0].depth_mm == 1000));
  REQUIRE((std::abs(points[0].z - 1.0) < 1e-12));
  REQUIRE((points[1].depth_mm == 2000));
  REQUIRE((std::abs(points[1].x - 0.02) < 1e-12));
}

TEST_CASE("an orientation with zero norm is rejected", "[reproject_3d]") {
  const std::array<uint16_t, 1> samples = {1000};
  auto pose = IdentityPose();
  pose.orientation[0] = 0.0;
  pose.orientation[1] = 0.0;
  pose.orientation[2] = 0.0;
  pose.orientation[3] = 0.0;
  REQUIRE_THROWS_AS(ReprojectImageTo3D(DepthRow(samples.data(), 1), Camera(100.0, 0.0, 0.0), pose),
                    InvalidInputException);
}

TEST_CASE("a non-finite orientation is rejected", "[reproject_3d]") {
  const std::array<uint16_t, 1> samples = {1000};
  const std::array<double, 3> bad = {std::numeric_limits<double>::quiet_NaN(),
                                     std::numeric_limits<double>::infinity(),
                                     -std::numeric_limits<double>::infinity()};
  for (const auto value : bad) {
    for (int32_t index = 0; index < 4; index++) {
      auto pose = IdentityPose();
      std::span(pose.orientation)[index] = value;
      REQUIRE_THROWS_AS(
          ReprojectImageTo3D(DepthRow(samples.data(), 1), Camera(100.0, 0.0, 0.0), pose),
          InvalidInputException);
    }
  }
}

TEST_CASE("a non-finite position is rejected", "[reproject_3d]") {
  const std::array<uint16_t, 1> samples = {1000};
  const std::array<double, 3> bad = {std::numeric_limits<double>::quiet_NaN(),
                                     std::numeric_limits<double>::infinity(),
                                     -std::numeric_limits<double>::infinity()};
  for (const auto value : bad) {
    for (int32_t index = 0; index < 3; index++) {
      auto pose = IdentityPose();
      std::span(pose.position)[index] = value;
      REQUIRE_THROWS_AS(
          ReprojectImageTo3D(DepthRow(samples.data(), 1), Camera(100.0, 0.0, 0.0), pose),
          InvalidInputException);
    }
  }
}

TEST_CASE("a non-finite camera intrinsic is rejected", "[reproject_3d]") {
  const std::array<uint16_t, 1> samples = {1000};
  const std::array<double, 3> bad = {std::numeric_limits<double>::quiet_NaN(),
                                     std::numeric_limits<double>::infinity(),
                                     -std::numeric_limits<double>::infinity()};
  const std::array<int32_t, 4> slots = {0, 2, 4, 5};
  for (const auto value : bad) {
    for (const auto slot : slots) {
      auto camera = Camera(100.0, 0.0, 0.0);
      camera.k[static_cast<size_t>(slot)] = value;
      REQUIRE_THROWS_AS(ReprojectImageTo3D(DepthRow(samples.data(), 1), camera, IdentityPose()),
                        InvalidInputException);
    }
  }
}

TEST_CASE("a scaled orientation rotates like its unit direction", "[reproject_3d]") {
  const std::array<uint16_t, 2> samples = {1000, 2000};
  const auto half_angle = std::numbers::pi / 4.0;
  auto unit_pose = IdentityPose();
  unit_pose.orientation[2] = std::sin(half_angle);
  unit_pose.orientation[3] = std::cos(half_angle);
  auto scaled_pose = IdentityPose();
  scaled_pose.orientation[2] = 2.0 * std::sin(half_angle);
  scaled_pose.orientation[3] = 2.0 * std::cos(half_angle);
  const auto expected =
      ReprojectImageTo3D(DepthRow(samples.data(), 2), Camera(100.0, 0.0, 0.0), unit_pose);
  const auto actual =
      ReprojectImageTo3D(DepthRow(samples.data(), 2), Camera(100.0, 0.0, 0.0), scaled_pose);
  REQUIRE((actual.size() == expected.size()));
  for (size_t index = 0; index < expected.size(); index++) {
    REQUIRE((std::abs(actual[index].x - expected[index].x) < 1e-12));
    REQUIRE((std::abs(actual[index].y - expected[index].y) < 1e-12));
    REQUIRE((std::abs(actual[index].z - expected[index].z) < 1e-12));
    REQUIRE((actual[index].depth_mm == expected[index].depth_mm));
  }
}

}
