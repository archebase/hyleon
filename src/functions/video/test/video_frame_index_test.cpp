#include <string>
#include <vector>

#include "catch.hpp"
#include "duckdb/hyleon/functions/video/video_decode.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::video {}
using namespace duckdb::hyleon::functions::video;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ExecuteExpectError;

void RequireRejected(duckdb::Connection& session, const std::string& sql) {
  const auto error = ExecuteExpectError(session, sql);
  INFO("statement: " << sql);
  INFO("error: " << error);
  REQUIRE((error.rfind("Invalid Input Error: frame_index must be zero or greater", 0) == 0));
  REQUIRE((error.find("frame_indices must contain only non-negative frame indexes") ==
           std::string::npos));
}

}

TEST_CASE("every negative frame index is refused with the same message", "[video_frame_index]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const std::string sample =
      "(SELECT content AS b FROM read_blob('src/functions/video/test/data/frames.h264')) AS s(b)";
  const std::string fmp4 =
      "(SELECT init.content AS i, fragment.content AS f FROM "
      "read_blob('src/functions/video/test/data/init.mp4') AS init, "
      "read_blob('src/functions/video/test/data/fragment.m4s') AS fragment) AS m(i, f)";

  const std::vector<std::string> refused = {
      "SELECT decode_h264_frame(s.b, -1) FROM " + sample,
      "SELECT decode_h264_frames(s.b, [0, -1]::INTEGER[]) FROM " + sample,
      "SELECT decode_h264_frames(s.b, [-1]::INTEGER[]) FROM " + sample,
      "SELECT decode_fmp4_frame(m.i, m.f, -1) FROM " + fmp4,
      "SELECT decode_fmp4_frames(m.i, m.f, [0, -1]::INTEGER[]) FROM " + fmp4};
  for (const auto& sql : refused) {
    RequireRejected(session, sql);
  }
}

TEST_CASE("a negative frame index is refused before the container is read", "[video_frame_index]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const std::vector<std::string> refused = {
      "SELECT decode_h264_frame(''::BLOB, -1)",
      "SELECT decode_h264_frames(''::BLOB, [-1]::INTEGER[])",
      "SELECT decode_fmp4_frame(''::BLOB, ''::BLOB, -1)",
      "SELECT decode_fmp4_frames(''::BLOB, ''::BLOB, [0, -1]::INTEGER[])"};
  for (const auto& sql : refused) {
    RequireRejected(session, sql);
  }
}

TEST_CASE("zero and positive frame indexes are accepted by the shared guard",
          "[video_frame_index]") {
  duckdb::hyleon::functions::video::RequireNonNegativeFrameIndex(0);
  duckdb::hyleon::functions::video::RequireNonNegativeFrameIndex(7);
  duckdb::hyleon::functions::video::RequireNonNegativeFrameIndexes({0, 3, 7});
  duckdb::hyleon::functions::video::RequireNonNegativeFrameIndexes({});
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::video::RequireNonNegativeFrameIndex(-1),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::video::RequireNonNegativeFrameIndexes({0, -2}),
                    duckdb::InvalidInputException);
}
