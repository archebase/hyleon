#include <string>
#include <vector>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/null_guard.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::video {}
using namespace duckdb::hyleon::functions::video;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::NullGuardCase;
using ::hyleon::testing::QueryRowsAsText;

void RequireSameResult(duckdb::Connection& session, const std::string& with_null,
                       const std::string& from, const std::string& without_null) {
  INFO("with NULL: " << with_null);
  INFO("default: " << without_null);
  const auto actual = QueryRowsAsText(session, "SELECT " + with_null + " FROM " + from);
  const auto expected = QueryRowsAsText(session, "SELECT " + without_null + " FROM " + from);
  REQUIRE((!actual.empty()));
  REQUIRE((actual == expected));
}

}

TEST_CASE("video scalar functions return a NULL row when a required argument is NULL",
          "[video_null_guard]") {
  const std::vector<NullGuardCase> cases = {
      {"decode_fmp4_frame(NULL::BLOB, 'm'::BLOB, 0)"},
      {"decode_fmp4_frame('i'::BLOB, NULL::BLOB, 0)"},
      {"decode_fmp4_frame('i'::BLOB, 'm'::BLOB, NULL::INTEGER)"},
      {"decode_fmp4_frames(NULL::BLOB, 'm'::BLOB, [0]::INTEGER[])"},
      {"decode_fmp4_frames('i'::BLOB, NULL::BLOB, [0]::INTEGER[])"},
      {"decode_fmp4_frames('i'::BLOB, 'm'::BLOB, NULL::INTEGER[])"},
      {"decode_h264_frame(NULL::BLOB, 0)"},
      {"decode_h264_frame('d'::BLOB, NULL::INTEGER)"},
      {"decode_h264_frames(NULL::BLOB, [0]::INTEGER[])"},
      {"decode_h264_frames('d'::BLOB, NULL::INTEGER[])"},
      {"decode_h264_all(NULL::BLOB)"},
      {"video_gop_split(NULL::BLOB)"},
      {"h264_access_units(NULL::BLOB)"}};
  EngineFixture fixture;
  RequireNullRows(fixture.Session(), cases);
}

TEST_CASE("an optional video argument falls back to its default when it is NULL",
          "[video_null_guard]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const std::string sample =
      "(SELECT content AS b FROM read_blob('src/functions/video/test/data/"
      "frames.h264')) AS s(b)";
  const std::string fmp4 =
      "(SELECT init.content AS i, fragment.content AS f FROM "
      "read_blob('src/functions/video/test/data/init.mp4') AS init, "
      "read_blob('src/functions/video/test/data/fragment.m4s') AS fragment) AS m(i, f)";

  RequireSameResult(session, "decode_h264_all(s.b, NULL::VARCHAR)", sample,
                    "decode_h264_all(s.b, 'jpeg')");
  RequireSameResult(session, "decode_h264_frame(s.b, 0, NULL::VARCHAR)", sample,
                    "decode_h264_frame(s.b, 0, 'jpeg')");
  RequireSameResult(session, "decode_h264_frames(s.b, [0]::INTEGER[], NULL::VARCHAR)", sample,
                    "decode_h264_frames(s.b, [0]::INTEGER[], 'jpeg')");
  RequireSameResult(session, "decode_fmp4_frame(m.i, m.f, 0, NULL::VARCHAR)", fmp4,
                    "decode_fmp4_frame(m.i, m.f, 0, 'jpeg')");
  RequireSameResult(session, "decode_fmp4_frames(m.i, m.f, [0]::INTEGER[], NULL::VARCHAR)", fmp4,
                    "decode_fmp4_frames(m.i, m.f, [0]::INTEGER[], 'jpeg')");
  RequireSameResult(session, "video_gop_split(s.b, NULL::INTEGER)", sample,
                    "video_gop_split(s.b, 20)");
}
