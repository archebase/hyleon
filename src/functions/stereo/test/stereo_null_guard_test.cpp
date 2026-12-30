#include <cstddef>
#include <string>
#include <vector>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/null_guard.hpp"
namespace duckdb::hyleon::functions::stereo {}
using namespace duckdb::hyleon::functions::stereo;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::NullGuardCase;

constexpr const char* kImage =
    "{'width': 16, 'height': 16, 'step': 16, 'encoding': 'gray8', 'is_bigendian': false, "
    "'data': repeat('\\x80', 256)::BLOB}";
constexpr const char* kCamera =
    "{'width': 16, 'height': 16, 'distortion_model': 'plumb_bob', "
    "'k': [100.0, 0.0, 8.0, 0.0, 100.0, 8.0, 0.0, 0.0, 1.0], "
    "'r': [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0], "
    "'p': [100.0, 0.0, 8.0, 0.0, 0.0, 100.0, 8.0, 0.0, 0.0, 0.0, 1.0, 0.0], "
    "'d': [0.0, 0.0, 0.0, 0.0, 0.0]}";

struct RectifyCall {
  const char* name;
  std::string left;
  std::string right;
  std::string left_camera;
  std::string right_camera;
};

std::string Rectify(const RectifyCall& call) {
  return "stereo_rectify(" + call.left + ", " + call.right + ", " + call.left_camera + ", " +
         call.right_camera + ", 'pinhole')";
}

}

TEST_CASE("stereo_rectify returns a NULL row when a required argument is NULL",
          "[stereo_null_guard]") {
  const std::string image = kImage;
  const std::string camera = kCamera;
  const std::string nothing = "NULL";
  const std::vector<RectifyCall> calls = {
      RectifyCall{"left", nothing, image, camera, camera},
      RectifyCall{"right", image, nothing, camera, camera},
      RectifyCall{"left camera", image, image, nothing, camera},
      RectifyCall{"right camera", image, image, camera, nothing}};
  const std::vector<NullGuardCase> cases = {
      NullGuardCase{Rectify(calls[0])}, NullGuardCase{Rectify(calls[1])},
      NullGuardCase{Rectify(calls[2])}, NullGuardCase{Rectify(calls[3])}};
  EngineFixture fixture;
  for (size_t index = 0; index < calls.size(); index++) {
    INFO("null argument: " << calls[index].name);
    RequireNullRows(fixture.Session(), std::vector<NullGuardCase>{cases[index]});
  }
}
