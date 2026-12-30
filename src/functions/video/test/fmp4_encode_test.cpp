#include "duckdb/hyleon/functions/video/fmp4_encode.hpp"
#include <asm-generic/errno.h>
extern "C" {
#include <libavutil/error.h>
}
#include "duckdb/hyleon/functions/video/video_decode.hpp"
#include "duckdb/hyleon/media/ffmpeg_support.hpp"

#include "catch.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;

namespace duckdb::hyleon::functions::video {
namespace {

struct ImageSize {
  uint32_t width = 0;
  uint32_t height = 0;
};

EncodeImage GradientFrame(ImageSize size, int64_t pts_us) {
  const auto width = size.width;
  const auto height = size.height;
  EncodeImage image;
  image.width = width;
  image.height = height;
  image.encoding = "rgb8";
  image.pts_us = pts_us;
  image.data.resize(static_cast<size_t>(width) * height * 3);
  for (uint32_t row = 0; row < height; row++) {
    for (uint32_t column = 0; column < width; column++) {
      const auto offset = (static_cast<size_t>(row) * width + column) * 3;
      image.data[offset] =
          static_cast<char>((static_cast<int64_t>(column) * 4 + pts_us / 40000) % 256);
      image.data[offset + 1] = static_cast<char>((row * 4) % 256);
      image.data[offset + 2] = static_cast<char>(128);
    }
  }
  return image;
}

void RequireRgbFmp4Segment(const Fmp4Segment& segment, ImageSize size, size_t frame_count) {
  REQUIRE((segment.width == size.width));
  REQUIRE((segment.height == size.height));
  REQUIRE((segment.frames == frame_count));
  REQUIRE((segment.init.compare(4, 4, "ftyp") == 0));
  REQUIRE((segment.init.find("moof") == string::npos));
  REQUIRE((segment.fragment.compare(4, 4, "moof") == 0));
  REQUIRE((segment.fragment.find("mdat") != string::npos));

  vector<int64_t> indices(frame_count);
  for (size_t index = 0; index < frame_count; index++) {
    indices[index] = static_cast<int64_t>(index);
  }
  const auto frames = DecodeFmp4FramesToFormat(segment.init, segment.fragment, indices, "rgb8");
  REQUIRE((frames.size() == frame_count));
  for (const auto& frame : frames) {
    REQUIRE((frame.size() == static_cast<size_t>(size.width) * size.height * 3));
  }
}

}

TEST_CASE("a run of rgb frames becomes a fragmented mp4", "[fmp4_encode]") {
  constexpr uint32_t WIDTH = 64;
  constexpr uint32_t HEIGHT = 48;
  vector<EncodeImage> images;
  for (size_t index = 0; index < 5; index++) {
    images.push_back(GradientFrame({WIDTH, HEIGHT}, static_cast<int64_t>(index) * 40000));
  }
  SECTION("the default bitrate overload") {
    RequireRgbFmp4Segment(EncodeImagesAsFmp4(images), {WIDTH, HEIGHT}, 5);
  }

  SECTION("threads, keyint_min and scenecut set") {
    Fmp4EncodeOptions settings;
    settings.threads = 2;
    settings.keyint_min = 2;
    settings.scenecut = false;
    RequireRgbFmp4Segment(EncodeImagesAsFmp4(images, settings), {WIDTH, HEIGHT}, 5);
  }
}

TEST_CASE("a run whose frames differ in size is refused", "[fmp4_encode]") {
  vector<EncodeImage> images;
  images.push_back(GradientFrame({64, 48}, 0));
  images.push_back(GradientFrame({64, 46}, 40000));
  REQUIRE_THROWS_AS(EncodeImagesAsFmp4(images), InvalidInputException);
}

TEST_CASE("a color run with an odd size is refused", "[fmp4_encode]") {
  vector<EncodeImage> images;
  images.push_back(GradientFrame({65, 48}, 0));
  REQUIRE_THROWS_AS(EncodeImagesAsFmp4(images), InvalidInputException);
}

TEST_CASE("a run with a preset libx264 rejects is refused", "[fmp4_encode]") {
  vector<EncodeImage> images;
  images.push_back(GradientFrame({64, 48}, 0));
  Fmp4EncodeOptions settings;
  settings.preset = "not-a-real-preset";
  REQUIRE_THROWS_AS(EncodeImagesAsFmp4(images, settings), InvalidInputException);
}

TEST_CASE("an FFmpeg allocation failure is classified as out of memory", "[fmp4_encode]") {
  SECTION("an ENOMEM status is an out of memory failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(ENOMEM), "encode a frame"),
                      OutOfMemoryException);
  }

  SECTION("a failed transfer is an I/O failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(EIO), "encode a frame"), IOException);
  }

  SECTION("a codec status stays an input failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(EINVAL), "encode a frame"),
                      InvalidInputException);
  }

  SECTION("a null allocation is an out of memory failure") {
    REQUIRE_THROWS_AS(
        duckdb::hyleon::media::AllocOrThrow(static_cast<uint8_t*>(nullptr), "an fmp4 frame"),
        OutOfMemoryException);
  }
}

TEST_CASE("an FFmpeg callback exception stays at the C boundary", "[fmp4_encode]") {
  SECTION("a callback that returns a value keeps it") {
    REQUIRE((duckdb::hyleon::media::GuardAvCallback(AVERROR(ENOMEM), [] { return 42; }) == 42));
  }

  SECTION("an allocation failure becomes the callback failure code") {
    REQUIRE((duckdb::hyleon::media::GuardAvCallback(
                 AVERROR(ENOMEM), []() -> int { throw std::bad_alloc(); }) == AVERROR(ENOMEM)));
  }

  SECTION("another exception becomes the callback failure code") {
    REQUIRE((duckdb::hyleon::media::GuardAvCallback(AVERROR(EIO), []() -> int {
               throw std::runtime_error("failed");
             }) == AVERROR(EIO)));
  }

  SECTION("a callback without a result swallows the exception") {
    REQUIRE_NOTHROW(
        duckdb::hyleon::media::GuardAvCallback([] { throw std::runtime_error("failed"); }));
  }
}

TEST_CASE("a codec failure keeps its own classification", "[fmp4_encode]") {
  SECTION("a full disk stays an input failure at the codec boundary") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAvCodec(AVERROR(ENOSPC), "open the encoder"),
                      InvalidInputException);
  }

  SECTION("an ENOMEM status stays an out of memory failure at the codec boundary") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAvCodec(AVERROR(ENOMEM), "open the encoder"),
                      OutOfMemoryException);
  }

  SECTION("a codec status stays an input failure at the codec boundary") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAvCodec(AVERROR(EINVAL), "open the encoder"),
                      InvalidInputException);
  }
}

TEST_CASE("an FFmpeg storage failure is classified as an I/O failure", "[fmp4_encode]") {
  SECTION("a full disk is an I/O failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(ENOSPC), "write a frame"),
                      IOException);
  }

  SECTION("an exceeded quota is an I/O failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(EDQUOT), "write a frame"),
                      IOException);
  }

  SECTION("a denied access is an I/O failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(EACCES), "write a frame"),
                      IOException);
  }

  SECTION("a refused operation is an I/O failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(EPERM), "write a frame"), IOException);
  }

  SECTION("a failed transfer is an I/O failure") {
    REQUIRE_THROWS_AS(duckdb::hyleon::media::CheckAv(AVERROR(EIO), "write a frame"), IOException);
  }
}

}
