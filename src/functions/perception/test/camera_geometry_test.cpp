#include "duckdb/hyleon/media/camera_geometry.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <stdexcept>

#include "catch.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/testing/image_fixture.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::testing;

namespace duckdb::hyleon::functions::perception {
namespace {

using ::hyleon::testing::ImageFrame;

bool Mentions(const string& message, const string& expected) {
  return message.find(expected) != string::npos;
}

ImageValue EncodingFrame(const char* encoding) {
  return ImageFrame(1, 1, 1, encoding, string(static_cast<size_t>(BytesPerPixel(encoding)), '\0'));
}

void RequireIntrinsicsLengthRefused(const vector<double>& intrinsics) {
  REQUIRE_THROWS_AS(RequireCameraIntrinsics(intrinsics, "camera k"), InvalidInputException);
}

void RequireIntrinsicsLengthNamed(const vector<double>& intrinsics) {
  try {
    RequireCameraIntrinsics(intrinsics, "left camera k");
    FAIL("three doubles must be refused");
  } catch (const InvalidInputException& error) {
    const string message(error.what());
    REQUIRE(Mentions(message, "left camera k must carry 9 doubles"));
    REQUIRE(Mentions(message, "3 given"));
  }
}

}

TEST_CASE("a distortion vector of the wrong length names the camera and the count",
          "[camera_geometry]") {
  const auto message = [](size_t actual, size_t expected) {
    try {
      RequireDoubleCount(actual, expected, "left camera d");
    } catch (const InvalidInputException& error) {
      return string(error.what());
    }
    return string();
  };
  REQUIRE((
      message(3, 5) ==
      R"({"exception_type":"Invalid Input","exception_message":"left camera d must carry 5 doubles, 3 given"})"));
  REQUIRE(message(5, 5).empty());
}

TEST_CASE("only a mono16 encoding is a mono16 image", "[camera_geometry]") {
  REQUIRE(IsMono16Image(EncodingFrame("mono16")));
  REQUIRE_FALSE(IsMono16Image(EncodingFrame("gray8")));
  REQUIRE_FALSE(IsMono16Image(EncodingFrame("rgb8")));
}

TEST_CASE("requiring a mono16 image names the caller's prefix", "[camera_geometry]") {
  const auto rgb = ImageFrame(2, 1, 2, "rgb8", string(6, '\0'));
  REQUIRE_THROWS_AS(static_cast<void>(RequireMono16Image(rgb, "depth image", rgb.encoding.c_str())),
                    InvalidInputException);
  try {
    static_cast<void>(RequireMono16Image(rgb, "depth image", rgb.encoding.c_str()));
    FAIL("a rgb8 frame must be refused");
  } catch (const InvalidInputException& error) {
    REQUIRE(Mentions(error.what(), "depth image must be mono16, rgb8 encoding given"));
  }
}

TEST_CASE("a made mono16 image carries a tight step and the requested plane", "[camera_geometry]") {
  const auto image = MakeMono16Image(4, 3, 24);
  REQUIRE((image.step == 8));
  REQUIRE((image.encoding == kMono16Encoding));
  REQUIRE((image.data.size() == 24));
}

TEST_CASE("camera intrinsics carry exactly nine doubles", "[camera_geometry]") {
  const vector<double> short_k = {1.0, 2.0, 3.0};
  const vector<double> k = {400.0, 0.0, 320.0, 0.0, 400.0, 240.0, 0.0, 0.0, 1.0};
  const vector<double> long_k(10, 1.0);

  RequireIntrinsicsLengthRefused(short_k);
  RequireIntrinsicsLengthRefused(long_k);
  RequireIntrinsicsLengthNamed(short_k);
  const auto values = RequireCameraIntrinsics(k, "camera k").Span();
  REQUIRE((values.data() == k.data()));
  REQUIRE((values.size() == 9));
}

TEST_CASE("a pinhole intrinsics block reads the focal lengths and the principal point",
          "[camera_geometry]") {
  const vector<double> k = {400.0, 0.0, 320.0, 0.0, 420.0, 240.0, 0.0, 0.0, 1.0};
  const auto intrinsics = ReadPinholeIntrinsics(k);
  REQUIRE((intrinsics.focal_x == 400.0));
  REQUIRE((intrinsics.focal_y == 420.0));
  REQUIRE((intrinsics.center_x == 320.0));
  REQUIRE((intrinsics.center_y == 240.0));
}

TEST_CASE("a non-finite scalar is refused", "[camera_geometry]") {
  REQUIRE_NOTHROW(RequireFiniteValue(1.0, "focal"));
  REQUIRE_THROWS_AS(RequireFiniteValue(std::numeric_limits<double>::quiet_NaN(), "focal"),
                    InvalidInputException);
  REQUIRE_THROWS_AS(RequireFiniteValue(std::numeric_limits<double>::infinity(), "focal"),
                    InvalidInputException);
  REQUIRE_THROWS_AS(RequireFiniteValue(-std::numeric_limits<double>::infinity(), "focal"),
                    InvalidInputException);
}

TEST_CASE("a non-finite list reports the offending index", "[camera_geometry]") {
  const vector<double> broken = {1.0, 2.0, std::numeric_limits<double>::quiet_NaN(), 4.0};
  const vector<double> finite = {1.0, 2.0, 3.0, 4.0};

  try {
    RequireFiniteValues(broken, "left camera k");
    FAIL("a NaN sample must be refused");
  } catch (const std::invalid_argument& error) {
    const string message(error.what());
    REQUIRE(Mentions(message, "left camera k must be finite"));
    REQUIRE(Mentions(message, "index 2"));
  }

  const auto values = RequireFiniteValues(finite, "left camera k");
  REQUIRE((values.data() == finite.data()));
  REQUIRE((values.size() == finite.size()));
}

TEST_CASE("a fixed-size non-finite span reports the same index", "[camera_geometry]") {
  const std::array<double, 9> broken = {
      400.0, 0.0, std::numeric_limits<double>::infinity(), 0.0, 420.0, 240.0, 0.0, 0.0, 1.0};
  const std::array<double, 9> finite = {400.0, 0.0, 320.0, 0.0, 420.0, 240.0, 0.0, 0.0, 1.0};

  try {
    RequireFiniteValues(std::span<const double>(broken.data(), broken.size()), "left camera k");
    FAIL("an infinite sample must be refused");
  } catch (const std::invalid_argument& error) {
    const string message(error.what());
    REQUIRE(Mentions(message, "left camera k must be finite"));
    REQUIRE(Mentions(message, "index 2"));
  }

  const auto values =
      RequireFiniteValues(std::span<const double>(finite.data(), finite.size()), "left camera k");
  REQUIRE((values.data() == finite.data()));
  REQUIRE((values.size() == finite.size()));
}

TEST_CASE("an image shape must be positive", "[camera_geometry]") {
  const auto zero_width = ImageFrame(0, 2, 0, "mono16", string(4, '\0'));
  const auto zero_height = ImageFrame(2, 0, 4, "mono16", string(4, '\0'));
  REQUIRE_THROWS_AS(ImageShapeOf(zero_width, "depth"), InvalidInputException);
  REQUIRE_THROWS_AS(ImageShapeOf(zero_height, "depth"), InvalidInputException);
  REQUIRE_NOTHROW(ImageShapeOf(ImageFrame(2, 2, 4, "mono16", string(8, '\0')), "depth"));
}

TEST_CASE("two images have to share one shape", "[camera_geometry]") {
  const auto wide = ImageFrame(4, 2, 8, "gray8", string(8, '\0'));
  const auto tall = ImageFrame(2, 4, 2, "gray8", string(8, '\0'));
  const auto same = ImageFrame(4, 2, 4, "gray8", string(8, '\0'));
  REQUIRE_NOTHROW(RequireSameImageShape(wide, same, "both frames"));
  REQUIRE_THROWS_AS(RequireSameImageShape(wide, tall, "both frames"), InvalidInputException);
}

TEST_CASE("a 3x3 transpose swaps the off-diagonal entries", "[camera_geometry]") {
  const std::array<double, 9> source = {1, 2, 3, 4, 5, 6, 7, 8, 9};
  std::array<double, 9> transposed{};
  Transpose3(source, transposed);
  const std::array<double, 9> expected = {1, 4, 7, 2, 5, 8, 3, 6, 9};
  REQUIRE((transposed == expected));
}

TEST_CASE("a projection matrix yields its 3x3 block", "[camera_geometry]") {
  const std::array<double, 12> projection = {400, 0, 320, 0, 0, 420, 240, 0, 0, 0, 1, 0};
  const auto block = ProjectionBlock(projection);
  const std::array<double, 9> expected = {400, 0, 320, 0, 420, 240, 0, 0, 1};
  REQUIRE((block.values == expected));
}

}
