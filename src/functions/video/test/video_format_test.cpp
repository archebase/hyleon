#include "duckdb/hyleon/functions/video/video_decode.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "catch.hpp"
#include "hyleon/testing/test_helpers.hpp"
using namespace ::hyleon::testing;

namespace duckdb::hyleon::functions::video {
namespace {

using ::hyleon::testing::JpegDimensions;
using ::hyleon::testing::ReadFile;
using ::hyleon::testing::SampleH264;

}

TEST_CASE("a decoded frame comes back in the format asked for", "[video_format]") {
  const auto sample = SampleH264();
  auto gray = DecodeH264FramesToFormat(sample, {0}, "gray8");
  auto rgb = DecodeH264FramesToFormat(sample, {0}, "rgb8");
  auto mono = DecodeH264FramesToFormat(sample, {0}, "mono16");
  REQUIRE((gray.size() == 1));
  REQUIRE(!gray[0].empty());
  REQUIRE((rgb[0].size() == gray[0].size() * 3));
  REQUIRE((mono[0].size() == gray[0].size() * 2));
}

TEST_CASE("a decode target size scales the frame it encodes", "[video_format]") {
  const auto sample = SampleH264();
  const auto native = DecodeH264FramesToFormat(sample, {0}, "jpeg");
  const auto native_size = JpegDimensions(native[0]);

  const auto scaled = DecodeH264FramesToFormat(sample, {0}, "jpeg", 32, 0);
  const auto scaled_size = JpegDimensions(scaled[0]);
  REQUIRE((std::max(scaled_size.width, scaled_size.height) == 32));
  REQUIRE((scaled_size.width * native_size.height == scaled_size.height * native_size.width));
  REQUIRE((scaled[0].size() < native[0].size()));

  const auto untouched = DecodeH264FramesToFormat(sample, {0}, "jpeg", 4096, 0);
  REQUIRE((untouched[0] == native[0]));

  const auto gray = DecodeH264FramesToFormat(sample, {0}, "gray8", 32, 0);
  REQUIRE((gray[0].size() == static_cast<size_t>(scaled_size.width) * scaled_size.height));
}

TEST_CASE("a decode target size keeps the aspect ratio of a non-square frame", "[video_format]") {
  const auto init = ReadFile("src/functions/video/test/data/init.mp4");
  const auto fragment = ReadFile("src/functions/video/test/data/fragment.m4s");
  const auto native = DecodeFmp4FramesToFormat(init, fragment, {0}, "jpeg");
  const auto native_size = JpegDimensions(native[0]);
  REQUIRE((native_size.width != native_size.height));

  const auto scaled = DecodeFmp4FramesToFormat(init, fragment, {0}, "jpeg", 32, 85);
  const auto scaled_size = JpegDimensions(scaled[0]);
  REQUIRE((scaled_size.width == 32));
  REQUIRE((scaled_size.height == native_size.height * 32 / native_size.width));
}

TEST_CASE("the jpeg quality changes the size of the encoded frame", "[video_format]") {
  const auto sample = SampleH264();
  const auto worst = DecodeH264FramesToFormat(sample, {0}, "jpeg", 0, 30);
  const auto better = DecodeH264FramesToFormat(sample, {0}, "jpeg", 0, 85);
  REQUIRE((worst[0].size() < better[0].size()));

  const auto legacy = DecodeH264FramesToJpeg(sample, {0});
  REQUIRE((DecodeH264FramesToFormat(sample, {0}, "jpeg")[0] == legacy[0]));
  REQUIRE((DecodeH264FramesToFormat(sample, {0}, "jpeg", 0, 0)[0] == legacy[0]));
  REQUIRE((DecodeH264FramesToFormat(sample, {0}, "jpeg", 0, 85)[0] != legacy[0]));
}

TEST_CASE("a decode target or quality outside its range is refused", "[video_format]") {
  const auto sample = SampleH264();
  REQUIRE_THROWS_AS(DecodeH264FramesToFormat(sample, {0}, "jpeg", -1), InvalidInputException);
  REQUIRE_THROWS_AS(DecodeH264FramesToFormat(sample, {0}, "jpeg", 0, -3), InvalidInputException);
  REQUIRE_THROWS_AS(DecodeH264FramesToFormat(sample, {0}, "jpeg", 0, 101), InvalidInputException);
}

TEST_CASE("decoding every frame indexes them from zero", "[video_format]") {
  const auto sample = SampleH264();
  auto frames = DecodeH264AllFrames(sample, "gray8");
  REQUIRE((frames.size() > 1));
  for (size_t index = 0; index < frames.size(); index++) {
    REQUIRE((frames[index].frame_index == static_cast<int64_t>(index)));
    REQUIRE((frames[index].data.size() == frames[0].data.size()));
  }
}

}
