#include "duckdb/hyleon/functions/perception/perception_math.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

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
using ::hyleon::testing::ReadMono16;

CameraInfoValue PinholeCamera(double focal, double cx, double cy) {
  CameraInfoValue info;
  info.width = 4;
  info.height = 1;
  info.distortion_model = "plumb_bob";
  info.k = {focal, 0.0, cx, 0.0, focal, cy, 0.0, 0.0, 1.0};
  info.r = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
  info.p = {focal, 0.0, cx, 0.0, 0.0, focal, cy, 0.0, 0.0, 0.0, 1.0, 0.0};
  info.d = {0.0, 0.0, 0.0, 0.0, 0.0};
  return info;
}

}

TEST_CASE("a disparity frame that is not mono16 is refused", "[perception_math]") {
  const auto disparity = ImageFrame(1, 1, 3, "rgb8", string(3, '\0'));
  REQUIRE_THROWS_AS(DepthFromDisparity(disparity, 100.0, 0.06), InvalidInputException);
}

TEST_CASE("a big-endian disparity frame yields the same depth as a host order one",
          "[perception_math]") {
  auto disparity = ImageFrame(2, 1, 4, "mono16", string("\x00\x01\x00\x04", 4));
  disparity.is_bigendian = true;

  const auto depth = DepthFromDisparity(disparity, 100.0, 0.06);
  REQUIRE((depth.data.size() == 4));
  REQUIRE((ReadMono16(depth, 0) == 6000));
  REQUIRE((ReadMono16(depth, 1) == 1500));
}

TEST_CASE("valid stats count zeros, in-range values and discontinuities", "[perception_math]") {
  const std::array<uint16_t, 4> samples = {0, 1000, 1000, 50000};
  const auto stats = DepthValidStats(Mono16Frame(4, 1, 8, samples), 1, 10000);
  REQUIRE((stats.zero_ratio == 0.25));
  REQUIRE((stats.valid_ratio == 0.5));
  REQUIRE((stats.edge_density == 0.5));
}

TEST_CASE("a reprojection mismatch in point counts is refused", "[perception_math]") {
  const auto camera = PinholeCamera(100.0, 2.0, 2.0);
  const std::vector<double> kp3d = {0.0, 0.0, 1.0, 1.0, 0.0, 1.0};
  const std::vector<double> kp2d = {2.0, 2.0};
  REQUIRE_THROWS_AS(CameraReprojectionError(kp2d, kp3d, camera), InvalidInputException);
}

}
