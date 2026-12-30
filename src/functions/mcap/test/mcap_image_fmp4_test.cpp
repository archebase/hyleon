#include "catch.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"

#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::CdrWriter;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::Rows;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WriteMcapFile;

struct ImageSize {
  uint32_t width = 0;
  uint32_t height = 0;
};

std::string ImageMessage(ImageSize size, const std::string& encoding, uint32_t step,
                         const std::string& pixels) {
  const auto width = size.width;
  const auto height = size.height;
  CdrWriter cdr;
  cdr.U32(0);
  cdr.U32(0);
  cdr.String("cam");
  cdr.U32(height);
  cdr.U32(width);
  cdr.String(encoding);
  cdr.Bool(false);
  cdr.U32(step);
  cdr.Bytes(pixels);
  return cdr.Payload();
}

struct Gradient {
  ImageSize size;
  uint32_t channels = 0;
  int64_t seed = 0;
};

std::string GradientPixels(const Gradient& gradient) {
  const auto width = gradient.size.width;
  const auto height = gradient.size.height;
  const auto channels = gradient.channels;
  const auto step = static_cast<int>(gradient.seed);
  std::string pixels(static_cast<size_t>(width) * height * channels, '\0');
  for (uint32_t row = 0; row < height; row++) {
    for (uint32_t column = 0; column < width; column++) {
      for (uint32_t channel = 0; channel < channels; channel++) {
        const auto offset = (static_cast<size_t>(row) * width + column) * channels + channel;
        pixels[offset] = static_cast<char>((column * 3 + row + step * 7 + channel * 11) % 256);
      }
    }
  }
  return pixels;
}

void WriteImageEpisode(const std::string& path) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(10);
  for (int index = 0; index < 7; index++) {
    messages.push_back(::hyleon::testing::ImageMessage(
        {.log_time_ns = 1000000000LL + index * 100000000LL,
         .data = ImageMessage({64, 48}, "rgb8", 64 * 3, GradientPixels({{64, 48}, 3, index}))}));
  }
  for (int index = 0; index < 3; index++) {
    messages.push_back(::hyleon::testing::ImageMessage(
        {.topic = "/cam_1/image_raw",
         .log_time_ns = 1000000000LL + index * 100000000LL,
         .data = ImageMessage({32, 24}, "mono8", 32, GradientPixels({{32, 24}, 1, index}))}));
  }
  WriteMcapFile(path, messages);
}

std::vector<duckdb::hyleon::functions::mcap::McapMessage> ImageMessages(
    const std::vector<int64_t>& log_times) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(log_times.size());
  for (size_t index = 0; index < log_times.size(); index++) {
    messages.push_back(::hyleon::testing::ImageMessage(
        {.log_time_ns = log_times[index],
         .data = ImageMessage({64, 48}, "rgb8", 64 * 3,
                              GradientPixels({{64, 48}, 3, static_cast<int64_t>(index)}))}));
  }
  return messages;
}

std::string ErrorOf(duckdb::Connection& session, const std::string& sql) {
  auto result = session.Query(sql);
  if (!result->HasError()) {
    return {};
  }
  return result->GetError();
}

std::vector<std::vector<std::string>> QueryRows(duckdb::Connection& session,
                                                const std::string& sql) {
  auto result = session.Query(sql);
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  return Rows(*result);
}

}

namespace {

void VerifyImageInitSegments(duckdb::Connection& session, const std::string& path) {
  const auto inits = QueryRows(session,
                               "SELECT source_topic, width, height, pixel_format, init_bytes "
                               "FROM mcap_images_fmp4_init('" +
                                   path + "', 5) ORDER BY source_topic");
  REQUIRE((inits.size() == 2));
  REQUIRE((inits[0][0] == "/cam_0/image_raw"));
  REQUIRE((inits[0][3] == "rgb8"));
  REQUIRE((std::stoi(inits[0][4]) > 0));
  REQUIRE((inits[1][0] == "/cam_1/image_raw"));
  REQUIRE((inits[1][3] == "gray8"));
}

void VerifyImageGroups(duckdb::Connection& session, const std::string& path) {
  const auto groups = QueryRows(session,
                                "SELECT source_topic, gop_index, image_count, fragment_bytes "
                                "FROM mcap_images_fmp4_gops('" +
                                    path +
                                    "', 5) "
                                    "ORDER BY source_topic, gop_index");
  REQUIRE((groups.size() == 3));
  REQUIRE((std::stoi(groups[0][2]) == 5));
  REQUIRE((std::stoi(groups[1][2]) == 2));
  REQUIRE((std::stoi(groups[2][2]) == 3));
  for (const auto& group : groups) {
    REQUIRE((std::stoi(group[3]) > 0));
  }
}

void VerifyImageFrames(duckdb::Connection& session, const std::string& path) {
  const auto frames = QueryRows(session,
                                "SELECT image_index, gop_index, index_in_gop "
                                "FROM mcap_images_fmp4_frames('" +
                                    path +
                                    "', 5) "
                                    "WHERE source_topic = '/cam_0/image_raw' ORDER BY image_index");
  REQUIRE((frames.size() == 7));
  REQUIRE((frames[0][1] == "0"));
  REQUIRE((frames[4][1] == "0"));
  REQUIRE((frames[5][1] == "1"));
  REQUIRE((frames[1][2] == "1"));
  REQUIRE((frames[5][2] == "0"));
}

void VerifyDecodedFrame(duckdb::Connection& session, const std::string& path) {
  const auto decoded =
      QueryRows(session,
                "SELECT octet_length(decode_fmp4_frame(i.init_segment, g.fragment, 0, 'rgb8')) "
                "FROM mcap_images_fmp4_init('" +
                    path +
                    "', 5) i "
                    "JOIN mcap_images_fmp4_gops('" +
                    path +
                    "', 5) g USING (source_topic) "
                    "WHERE g.source_topic = '/cam_0/image_raw' AND g.gop_index = 0");
  REQUIRE((decoded.size() == 1));
  REQUIRE((std::stoi(decoded[0][0]) == 64 * 48 * 3));
}

struct BadLayoutCase {
  std::string name;
  std::string payload;
  std::vector<std::string> fragments;
};

std::string BrokenImageError(duckdb::Connection& session, const BadLayoutCase& layout) {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_bad_layout_" + layout.name + ".mcap");
  WriteMcapFile(
      path,
      {::hyleon::testing::ImageMessage({.log_time_ns = 1000000000LL, .data = layout.payload})});
  return ErrorOf(session, "SELECT * FROM mcap_images_fmp4_gops('" + path + "', 5)");
}

void VerifyLayoutError(duckdb::Connection& session, const BadLayoutCase& layout) {
  const auto error = BrokenImageError(session, layout);
  REQUIRE((error.find("mcap_images_fmp4") != std::string::npos));
  for (const auto& fragment : layout.fragments) {
    INFO(fragment);
    REQUIRE((error.find(fragment) != std::string::npos));
  }
}

}

TEST_CASE("an image topic becomes an init segment, groups and frames", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_test.mcap");
  WriteImageEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  VerifyImageInitSegments(session, path);
  VerifyImageGroups(session, path);
  VerifyImageFrames(session, path);
  VerifyDecodedFrame(session, path);
}

TEST_CASE("an image whose declared layout overruns its payload is rejected", "[mcap_image_fmp4]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  SECTION("step shorter than a row") {
    VerifyLayoutError(
        session,
        {"short_step",
         ImageMessage({64, 48}, "rgb8", 64, GradientPixels({{64, 48}, 3, 1})),
         {"/cam_0/image_raw", "64x48 image", "step of 64 bytes, shorter than its row of 192"}});
  }

  SECTION("data shorter than the rows it declares") {
    VerifyLayoutError(session, {"short_data",
                                ImageMessage({64, 48}, "rgb8", 192, std::string(100, '\0')),
                                {"/cam_0/image_raw", "100 bytes, its rows need 9216"}});
  }

  SECTION("step far beyond the payload") {
    VerifyLayoutError(
        session, {"huge_step",
                  ImageMessage({64, 48}, "rgb8", 4294967295U, GradientPixels({{64, 48}, 3, 1})),
                  {"/cam_0/image_raw", "carries a 64x48 image", "its rows need "}});
  }

  SECTION("an image with no pixels") {
    VerifyLayoutError(
        session, {"no_pixels", ImageMessage({64, 0}, "rgb8", 0, std::string()), {"no pixels"}});
  }

  SECTION("a row longer than the addressable size") {
    VerifyLayoutError(session, {"row_overflow",
                                ImageMessage({4294967295U, 4294967295U}, "rgb8", 0, std::string()),
                                {"overflows the addressable size"}});
  }

  SECTION("a step of zero falls back to the row width") {
    const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_zero_step.mcap");
    WriteMcapFile(
        path, {::hyleon::testing::ImageMessage(
                  {.log_time_ns = 1000000000LL,
                   .data = ImageMessage({64, 48}, "rgb8", 0, GradientPixels({{64, 48}, 3, 1}))})});
    const auto groups = QueryRows(session,
                                  "SELECT image_count, width, height "
                                  "FROM mcap_images_fmp4_gops('" +
                                      path + "', 5)");
    REQUIRE((groups.size() == 1));
    REQUIRE((groups[0][1] == "64"));
    REQUIRE((groups[0][2] == "48"));
  }
}

TEST_CASE("a step wider than the row is trimmed to the row", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_padded.mcap");
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(3);
  for (int index = 0; index < 3; index++) {
    const auto row = GradientPixels({{64, 48}, 3, index});
    std::string padded(static_cast<size_t>(256) * 48, '\0');
    for (size_t line = 0; line < 48; line++) {
      padded.replace(line * 256, 192, row, line * 192, 192);
    }
    messages.push_back(
        ::hyleon::testing::ImageMessage({.log_time_ns = 1000000000LL + index * 100000000LL,
                                         .data = ImageMessage({64, 48}, "rgb8", 256, padded)}));
  }
  WriteMcapFile(path, messages);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto groups = QueryRows(session,
                                "SELECT image_count, width, height, fragment_bytes "
                                "FROM mcap_images_fmp4_gops('" +
                                    path + "', 3)");
  REQUIRE((groups.size() == 1));
  REQUIRE((groups[0][0] == "3"));
  REQUIRE((groups[0][1] == "64"));
  REQUIRE((groups[0][2] == "48"));
  REQUIRE((std::stoi(groups[0][3]) > 0));

  const auto decoded = QueryRows(
      session,
      "SELECT octet_length(decode_fmp4_frame(i.init_segment, g.fragment, 0, 'rgb8')) "
      "FROM mcap_images_fmp4_init('" +
          path + "', 3) i JOIN mcap_images_fmp4_gops('" + path + "', 3) g USING (source_topic)");
  REQUIRE((decoded.size() == 1));
  REQUIRE((std::stoi(decoded[0][0]) == 64 * 48 * 3));
}

TEST_CASE("an image step whose high bit is set is reported as a large unsigned step",
          "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_high_bit.mcap");
  const auto pixels = GradientPixels({{64, 48}, 3, 1});
  WriteMcapFile(path, {::hyleon::testing::ImageMessage(
                          {.log_time_ns = 1000000000LL,
                           .data = ImageMessage({64, 48}, "rgb8", 0x80000000U, pixels)})});

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto error = ErrorOf(session, "SELECT * FROM mcap_images_fmp4_gops('" + path + "', 5)");
  INFO(error);
  REQUIRE((error.find("mcap_images_fmp4") != std::string::npos));
  REQUIRE((error.find("its rows need 103079215104") != std::string::npos));
}

TEST_CASE("an image topic whose log times run backwards is rejected", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_backwards.mcap");
  WriteMcapFile(path, ImageMessages({1000000000LL, 900000000LL}));

  EngineFixture fixture;
  auto& session = fixture.Session();

  for (const std::string function : {"mcap_images_fmp4_init", "mcap_images_fmp4_gops"}) {
    std::string sql = "SELECT * FROM ";
    sql += function;
    sql += "('";
    sql += path;
    sql += "', 5)";
    const auto error = ErrorOf(session, sql);
    REQUIRE((error.find("mcap_images_fmp4") != std::string::npos));
    REQUIRE((error.find("/cam_0/image_raw") != std::string::npos));
    REQUIRE((error.find("1000000000") != std::string::npos));
    REQUIRE((error.find("900000000") != std::string::npos));
    REQUIRE((error.find("earlier") != std::string::npos));
  }
}

TEST_CASE("an image topic whose log times span more than a BIGINT is rejected",
          "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_beyond_int64.mcap");
  WriteMcapFile(path, ImageMessages({std::numeric_limits<int64_t>::max(),
                                     std::numeric_limits<int64_t>::max() - 1000}));

  EngineFixture fixture;
  auto& session = fixture.Session();

  for (const std::string function : {"mcap_images_fmp4_init", "mcap_images_fmp4_gops"}) {
    std::string sql = "SELECT * FROM ";
    sql += function;
    sql += "('";
    sql += path;
    sql += "', 5)";
    const auto error = ErrorOf(session, sql);
    REQUIRE((error.find("mcap_images_fmp4") != std::string::npos));
    REQUIRE((error.find("/cam_0/image_raw") != std::string::npos));
    REQUIRE((error.find("9223372036854775807") != std::string::npos));
  }
}

void RequireMonotonicGroups(duckdb::Connection& session, const std::string& path) {
  const auto groups = QueryRows(session,
                                "SELECT image_count, gop_start_time_ns, gop_end_time_ns "
                                "FROM mcap_images_fmp4_gops('" +
                                    path + "', 2) ORDER BY gop_index");
  REQUIRE((groups.size() == 2));
  REQUIRE((groups[0][0] == "2"));
  REQUIRE((groups[0][1] == "1000000000"));
  REQUIRE((groups[0][2] == "1100000000"));
  REQUIRE((groups[1][0] == "1"));
  REQUIRE((groups[1][1] == "1200000000"));
  REQUIRE((groups[1][2] == "1200000000"));
}

void RequireMonotonicFrames(duckdb::Connection& session, const std::string& path) {
  const auto frames = QueryRows(session, "SELECT log_time_ns FROM mcap_images_fmp4_frames('" +
                                             path + "', 2) ORDER BY image_index");
  REQUIRE((frames.size() == 3));
  REQUIRE((frames[0][0] == "1000000000"));
  REQUIRE((frames[1][0] == "1100000000"));
  REQUIRE((frames[2][0] == "1200000000"));
}

void RequireMonotonicDecoded(duckdb::Connection& session, const std::string& path) {
  const auto decoded = QueryRows(
      session,
      "SELECT octet_length(decode_fmp4_frame(i.init_segment, g.fragment, 0, 'rgb8')) "
      "FROM mcap_images_fmp4_init('" +
          path + "', 2) i JOIN mcap_images_fmp4_gops('" + path + "', 2) g USING (source_topic)");
  REQUIRE((decoded.size() == 2));
  for (const auto& row : decoded) {
    REQUIRE((std::stoi(row[0]) == 64 * 48 * 3));
  }
}

TEST_CASE("a monotonic image topic keeps its group times and frame rows", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_monotonic.mcap");
  WriteMcapFile(path, ImageMessages({1000000000LL, 1100000000LL, 1200000000LL}));

  EngineFixture fixture;
  auto& session = fixture.Session();

  RequireMonotonicGroups(session, path);
  RequireMonotonicFrames(session, path);
  RequireMonotonicDecoded(session, path);
}

TEST_CASE("a negative image gop size is refused instead of wrapping", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_negative_gop.mcap");
  WriteImageEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const std::vector<std::string> functions = {"mcap_images_fmp4_init", "mcap_images_fmp4_gops",
                                              "mcap_images_fmp4_frames"};
  for (const auto& function : functions) {
    std::string sql = "SELECT * FROM ";
    sql += function;
    sql += "('";
    sql += path;
    sql += "', -5)";
    auto result = session.Query(sql);
    if (!result->HasError()) {
      Rows(*result);
    }
    REQUIRE((result->HasError()));
    REQUIRE(
        (result->GetError().find("gop_frames must be at least 1, -5 given") != std::string::npos));
  }
}

TEST_CASE("a non-finite or out-of-range fps is refused before the encoder opens",
          "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_bad_fps.mcap");
  WriteImageEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const std::vector<std::string> functions = {"mcap_images_fmp4_init", "mcap_images_fmp4_gops",
                                              "mcap_images_fmp4_frames"};
  for (const auto& function : functions) {
    for (const auto& fps : {std::string("'nan'::DOUBLE"), std::string("'inf'::DOUBLE"),
                            std::string("'-inf'::DOUBLE"), std::string("1000.5")}) {
      INFO(function);
      INFO(fps);
      std::string sql = "SELECT * FROM ";
      sql += function;
      sql += "('";
      sql += path;
      sql += "', fps => ";
      sql += fps;
      sql += ")";
      const auto error = ErrorOf(session, sql);
      REQUIRE(
          (error.find("mcap_images_fmp4: fps must be between 0 and 1000") != std::string::npos));
    }
  }
}

bool AllRowSizes(const std::vector<std::vector<std::string>>& rows, size_t width) {
  return std::ranges::all_of(rows, [width](const auto& row) { return row.size() == width; });
}

bool AllNonEmptyColumn(const std::vector<std::vector<std::string>>& rows, size_t column) {
  return std::ranges::all_of(rows, [column](const auto& row) { return !row[column].empty(); });
}

bool AllPositiveColumn(const std::vector<std::vector<std::string>>& rows, size_t column) {
  return std::ranges::all_of(rows,
                             [column](const auto& row) { return std::stoll(row[column]) > 0; });
}

TEST_CASE("each fmp4 role fills its own column list", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_roles.mcap");
  WriteImageEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto init =
      Rows(*session.Query("SELECT source_topic, width, height, pixel_format, "
                          "init_bytes, init_segment FROM mcap_images_fmp4_init('" +
                          path + "') ORDER BY source_topic"));
  REQUIRE((init.size() == 2));
  REQUIRE(AllRowSizes(init, 6));
  REQUIRE(AllPositiveColumn(init, 4));
  REQUIRE(AllNonEmptyColumn(init, 5));

  const auto gops =
      Rows(*session.Query("SELECT source_topic, gop_index, first_image_index, "
                          "image_count, width, height, pixel_format, "
                          "gop_start_time_ns, gop_end_time_ns, fragment_bytes, "
                          "fragment FROM mcap_images_fmp4_gops('" +
                          path + "') ORDER BY source_topic, gop_index"));
  REQUIRE(!gops.empty());
  REQUIRE(AllRowSizes(gops, 11));
  REQUIRE(AllNonEmptyColumn(gops, 10));

  const auto frames =
      Rows(*session.Query("SELECT source_topic, image_index, gop_index, "
                          "index_in_gop, log_time_ns, width, height FROM "
                          "mcap_images_fmp4_frames('" +
                          path + "') ORDER BY source_topic, image_index"));
  REQUIRE((frames.size() == 10));
  REQUIRE(AllRowSizes(frames, 7));
}

void WriteVideoEpisode(const std::string& path) {
  const std::array<bool, 8> keyframes = {true, false, false, true, false, false, false, true};
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  for (size_t index = 0; index < 8; index++) {
    messages.push_back(::hyleon::testing::CompressedVideoMessage(
        {"/cam_0/compressed", 1000000000LL + static_cast<int64_t>(index),
         static_cast<uint32_t>(index), ::hyleon::testing::H264Frame(std::span(keyframes)[index])}));
  }
  WriteMcapFile(path, messages);
}

TEST_CASE("a video episode reports the gop each frame belongs to", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_video_gop_index.mcap");
  WriteVideoEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto reader =
      QueryRows(session, "SELECT gop_index, frame_index_in_gop FROM mcap_video_frames('" + path +
                             "', 2) ORDER BY frame_index");
  const auto frames =
      QueryRows(session, "SELECT gop_index, index_in_gop FROM mcap_images_fmp4_frames('" + path +
                             "', 2) ORDER BY image_index");
  REQUIRE((reader.size() == 8));
  REQUIRE((frames.size() == 8));
  REQUIRE((frames == reader));
  const std::array<std::pair<const char*, const char*>, 8> expected = {
      std::pair{"0", "0"}, std::pair{"0", "1"}, std::pair{"1", "0"}, std::pair{"2", "0"},
      std::pair{"2", "1"}, std::pair{"3", "0"}, std::pair{"3", "1"}, std::pair{"4", "0"}};
  for (size_t index = 0; index < frames.size(); index++) {
    const auto& entry = std::span(expected)[index];
    REQUIRE((frames[index][0] == entry.first));
    REQUIRE((frames[index][1] == entry.second));
  }
}

TEST_CASE("frames refuse an image whose width or height overflows INTEGER", "[mcap_image_fmp4]") {
  const ScratchPath path("/tmp/hyleon_mcap_image_fmp4_oversize_frame.mcap");
  WriteMcapFile(
      path,
      {::hyleon::testing::ImageMessage(
          {.log_time_ns = 1000000000LL,
           .data = ImageMessage({4294967295U, 4294967295U}, "rgb8", 0, std::string(16, '\0'))})});

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto error =
      ErrorOf(session, "SELECT width, height FROM mcap_images_fmp4_frames('" + path + "')");
  INFO(error);
  REQUIRE((error.find("an image width on topic \"/cam_0/image_raw\" is 4294967295") !=
           std::string::npos));
}
