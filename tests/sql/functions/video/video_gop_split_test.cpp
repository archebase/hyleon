#include "hyleon/sql/functions/video_gop_split.hpp"
#include <cstddef>
#include <cstdint>
#include "hyleon/sql/functions/video_decode.hpp"

#include "catch.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace ::hyleon::testing;

namespace hyleon::sql {
namespace {

using ::hyleon::testing::SampleH264;

}

TEST_CASE("the groups account for every frame of the stream", "[video_gop_split]") {
  const auto sample = SampleH264();
  const auto frames = DecodeH264AllFrames(sample, "gray8");
  const auto gops = SplitH264Gops(sample, 20);
  REQUIRE(!gops.empty());
  int64_t total = 0;
  for (const auto& gop : gops) {
    REQUIRE(!gop.segment.empty());
    total += gop.frame_count;
  }
  REQUIRE((total == static_cast<int64_t>(frames.size())));
  REQUIRE((gops.front().first_frame == 0));
}

TEST_CASE("a limit of one frame cuts one group per frame", "[video_gop_split]") {
  const auto sample = SampleH264();
  const auto frames = DecodeH264AllFrames(sample, "gray8");
  const auto gops = SplitH264Gops(sample, 1);
  REQUIRE((gops.size() == frames.size()));
  for (const auto& gop : gops) {
    REQUIRE((gop.frame_count == 1));
  }
}

TEST_CASE("every group decodes on its own", "[video_gop_split]") {
  const auto sample = SampleH264();
  for (const auto& gop : SplitH264Gops(sample, 20)) {
    const auto decoded = DecodeH264FramesToFormat(gop.segment, {0}, "gray8");
    REQUIRE((decoded.size() == 1));
    REQUIRE(!decoded[0].empty());
  }
  for (const auto& gop : SplitH264Gops(sample, 1)) {
    if (!gop.starts_with_key_frame) {
      continue;
    }
    const auto decoded = DecodeH264FramesToFormat(gop.segment, {0}, "gray8");
    REQUIRE(!decoded[0].empty());
  }
  REQUIRE(SplitH264Gops(sample, 20).front().starts_with_key_frame);
  REQUIRE(!SplitH264Gops(sample, 1).back().starts_with_key_frame);
}

TEST_CASE("a group limit below one is refused", "[video_gop_split]") {
  REQUIRE_THROWS_AS(SplitH264Gops(SampleH264(), 0), InvalidInputException);
}

TEST_CASE("the access units account for every frame of the stream", "[video_gop_split]") {
  const auto sample = SampleH264();
  const auto frames = DecodeH264AllFrames(sample, "gray8");
  const auto units = SplitH264AccessUnits(sample);
  REQUIRE((units.size() == frames.size()));
}

TEST_CASE("an access unit delimiter does not become an access unit", "[video_gop_split]") {
  const auto sample = SampleH264();
  const auto units = SplitH264AccessUnits(sample);
  REQUIRE(!units.empty());
  const string delimiter("\x00\x00\x01\x09\xf0", 5);
  string with_delimiters;
  for (const auto& unit : units) {
    with_delimiters += delimiter;
    with_delimiters += unit.data;
  }
  const auto delimited = SplitH264AccessUnits(with_delimiters);
  REQUIRE((delimited.size() == units.size()));
  for (size_t index = 0; index < delimited.size(); index++) {
    REQUIRE(!delimited[index].data.empty());
    REQUIRE((delimited[index].is_key_frame == units[index].is_key_frame));
  }
}

TEST_CASE("an access unit delimiter does not become a GOP frame", "[video_gop_split]") {
  const auto sample = SampleH264();
  const auto units = SplitH264AccessUnits(sample);
  REQUIRE(!units.empty());
  const string delimiter("\x00\x00\x01\x09\xf0", 5);
  string with_delimiters;
  for (const auto& unit : units) {
    with_delimiters += delimiter;
    with_delimiters += unit.data;
  }
  for (const int32_t limit : {20, 1}) {
    const auto plain = SplitH264Gops(sample, limit);
    const auto delimited = SplitH264Gops(with_delimiters, limit);
    REQUIRE((delimited.size() == plain.size()));
    for (size_t index = 0; index < plain.size(); index++) {
      INFO("limit=" << limit << " gop=" << index);
      REQUIRE((delimited[index].frame_count == plain[index].frame_count));
      REQUIRE((delimited[index].first_frame == plain[index].first_frame));
      REQUIRE((delimited[index].starts_with_key_frame == plain[index].starts_with_key_frame));
      REQUIRE(!delimited[index].segment.empty());
    }
  }
}

}
