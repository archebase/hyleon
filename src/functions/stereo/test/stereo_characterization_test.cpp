#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "catch.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::stereo {}
using namespace duckdb::hyleon::functions::stereo;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;

constexpr int32_t kWidth = 24;
constexpr int32_t kHeight = 16;

duckdb::hyleon::types::ImageValue GrayFrame(int32_t step, unsigned char seed) {
  duckdb::hyleon::types::ImageValue image;
  image.width = kWidth;
  image.height = kHeight;
  image.step = step;
  image.encoding = "gray8";
  image.data.assign(static_cast<size_t>(step) * static_cast<size_t>(kHeight), '\0');
  for (int32_t row = 0; row < kHeight; row++) {
    for (int32_t column = 0; column < kWidth; column++) {
      image.data[static_cast<size_t>(row) * static_cast<size_t>(step) +
                 static_cast<size_t>(column)] =
          static_cast<char>(static_cast<unsigned char>(seed + column * 7 + row * 13));
    }
  }
  return image;
}

duckdb::hyleon::types::ImageValue Mono16Frame(int32_t step, unsigned char seed) {
  duckdb::hyleon::types::ImageValue image;
  image.width = kWidth;
  image.height = kHeight;
  image.step = step;
  image.encoding = duckdb::hyleon::types::kMono16Encoding;
  image.data.assign(static_cast<size_t>(step) * static_cast<size_t>(kHeight), '\0');
  for (int32_t row = 0; row < kHeight; row++) {
    for (int32_t column = 0; column < kWidth; column++) {
      const auto value = static_cast<uint16_t>(seed * 257U + column * 911U + row * 37U);
      const auto offset =
          static_cast<size_t>(row) * static_cast<size_t>(step) + static_cast<size_t>(column) * 2;
      image.data[offset] = static_cast<char>(value & 0xFFU);
      image.data[offset + 1] = static_cast<char>(value >> 8U);
    }
  }
  return image;
}

duckdb::hyleon::types::CameraInfoValue Camera(const std::string& model, double baseline,
                                              bool wide) {
  duckdb::hyleon::types::CameraInfoValue camera;
  camera.width = kWidth;
  camera.height = kHeight;
  camera.distortion_model = model;
  if (model == "fisheye") {
    camera.k = {18.0, 0, 11.5, 0, 18.0, 7.5, 0, 0, 1};
    camera.d = {0.04, -0.01, 0.001, 0.0002};
  } else {
    camera.k = {20.0, 0, 11.5, 0, 20.0, 7.5, 0, 0, 1};
    camera.d = {0.03, -0.015, 0.0005, 0.0003, 0.0};
  }
  camera.k[2] = wide ? 10.5 : 11.5;
  camera.p = {camera.k[0], 0, camera.k[2], baseline, 0, camera.k[4], camera.k[5], 0, 0, 0, 1, 0};
  return camera;
}

std::array<char, 16> HexDigits() {
  std::array<char, 16> digits{};
  for (size_t index = 0; index < digits.size(); index++) {
    digits.at(index) = static_cast<char>(index < 10 ? '0' + index : 'a' + (index - 10));
  }
  return digits;
}

std::string HashOf(const std::string& bytes) {
  const auto digits = HexDigits();
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (const auto byte : bytes) {
    hash ^= static_cast<unsigned char>(byte);
    hash *= 0x100000001b3ULL;
  }
  std::string out;
  out.reserve(digits.size());
  for (size_t shift = 0; shift < digits.size(); shift++) {
    out.push_back(digits.at(static_cast<size_t>((hash >> (shift * 4U)) & 0x0FULL)));
  }
  return out;
}

struct Eye {
  duckdb::hyleon::types::ImageValue left;
  duckdb::hyleon::types::ImageValue right;
  duckdb::hyleon::types::CameraInfoValue left_camera;
  duckdb::hyleon::types::CameraInfoValue right_camera;
};

std::vector<std::string> FieldsOf(duckdb::QueryResult& result) {
  auto chunk = result.Fetch();
  REQUIRE(chunk);
  REQUIRE((chunk->size() == 1));
  std::vector<std::string> fields;
  for (duckdb::idx_t column = 0; column < chunk->ColumnCount(); column++) {
    fields.push_back(chunk->GetValue(column, 0).ToString());
  }
  return fields;
}

std::vector<std::string> ExecuteRow(const Eye& eye, const std::string& model) {
  EngineFixture fixture;
  auto statement = fixture.Session().Prepare(
      "SELECT hex(pair.left_rect.data), hex(pair.right_rect.data), pair.left_rect.width, "
      "pair.left_rect.height, pair.left_rect.step, pair.left_rect.encoding "
      "FROM (SELECT stereo_rectify($1, $2, $3, $4, $5) AS pair) AS t");
  REQUIRE((!statement->HasError()));
  auto result = statement->Execute(
      duckdb::hyleon::types::MakeImage(eye.left), duckdb::hyleon::types::MakeImage(eye.right),
      duckdb::hyleon::types::MakeCameraInfo(eye.left_camera),
      duckdb::hyleon::types::MakeCameraInfo(eye.right_camera), duckdb::Value(model));
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  return FieldsOf(*result);
}

std::vector<std::string> ExecuteTwoRows(const Eye& first, const Eye& second,
                                        const std::string& model) {
  EngineFixture fixture;
  auto statement = fixture.Session().Prepare(
      "SELECT hex(a.left_rect.data), hex(a.right_rect.data), hex(b.left_rect.data), "
      "hex(b.right_rect.data) FROM (SELECT stereo_rectify($1, $2, $3, $4, $5) AS a, "
      "stereo_rectify($6, $7, $8, $9, $10) AS b) AS t");
  REQUIRE((!statement->HasError()));
  auto result = statement->Execute(
      duckdb::hyleon::types::MakeImage(first.left), duckdb::hyleon::types::MakeImage(first.right),
      duckdb::hyleon::types::MakeCameraInfo(first.left_camera),
      duckdb::hyleon::types::MakeCameraInfo(first.right_camera), duckdb::Value(model),
      duckdb::hyleon::types::MakeImage(second.left), duckdb::hyleon::types::MakeImage(second.right),
      duckdb::hyleon::types::MakeCameraInfo(second.left_camera),
      duckdb::hyleon::types::MakeCameraInfo(second.right_camera), duckdb::Value(model));
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  return FieldsOf(*result);
}

duckdb::hyleon::types::ImageValue JpegFrame(int32_t step, unsigned char seed) {
  (void)step;
  (void)seed;
  duckdb::hyleon::types::ImageValue image;
  image.width = 64;
  image.height = 64;
  image.encoding = "jpeg";
  image.data = ::hyleon::testing::SampleJpeg();
  return image;
}

struct GoldenFixture {
  const char* name;
  duckdb::hyleon::types::ImageValue (*make)(int32_t step, unsigned char seed);
  int32_t step;
  const char* model;
  const char* digest;
};

}

TEST_CASE("stereo_rectify output stays byte identical to the per-row path",
          "[stereo_characterization]") {
  const std::array<GoldenFixture, 6> fixtures = {{
      {"gray8 step == width", GrayFrame, kWidth, "pinhole", "b0a574cbd16f61c121bd0550476359a9"},
      {"gray8 step > width", GrayFrame, kWidth + 5, "pinhole", "b0a574cbd16f61c121bd0550476359a9"},
      {"mono16", Mono16Frame, kWidth * 2 + 4, "pinhole", "1b20e68a2972f8c424ae1872c3366de5"},
      {"mono16 step == width", Mono16Frame, kWidth * 2, "pinhole",
       "1b20e68a2972f8c424ae1872c3366de5"},
      {"pinhole", GrayFrame, kWidth, "radtan", "b0a574cbd16f61c121bd0550476359a9"},
      {"fisheye", GrayFrame, kWidth, "fisheye", "b203cfb04b72d0038dcedf1608e07cbd"},
  }};

  for (const auto& fixture : fixtures) {
    INFO(fixture.name);
    const Eye eye{fixture.make(fixture.step, 0x11), fixture.make(fixture.step, 0x6D),
                  Camera(fixture.model, 0.0, false), Camera(fixture.model, -1.4, false)};
    const auto observed = ExecuteRow(eye, fixture.model);
    REQUIRE((observed.size() == 6));
    const auto digest = HashOf(observed[0]) + HashOf(observed[1]);
    CHECK((digest == fixture.digest));
    CHECK((observed[2] == std::to_string(kWidth)));
    CHECK((observed[3] == std::to_string(kHeight)));
    CHECK((observed[4] == std::to_string(kWidth)));
    CHECK((observed[5] == "gray8"));
  }
}

TEST_CASE("stereo_rectify keeps the jpeg path byte identical", "[stereo_characterization]") {
  const auto jpeg = JpegFrame(0, 0);
  const Eye eye{jpeg, jpeg, Camera("pinhole", 0.0, false), Camera("pinhole", -24.0, false)};
  const auto observed = ExecuteRow(eye, "pinhole");
  REQUIRE((observed.size() == 6));
  const auto digest = HashOf(observed[0]) + HashOf(observed[1]);
  CHECK((digest == "6fc6d0ce9df3c58f6fc6d0ce9df3c58f"));
  CHECK((observed[2] == "64"));
  CHECK((observed[3] == "64"));
  CHECK((observed[4] == "64"));
  CHECK((observed[5] == "gray8"));
}

TEST_CASE("stereo_rectify groups rows by their own calibration", "[stereo_characterization]") {
  const Eye first{GrayFrame(kWidth, 0x11), GrayFrame(kWidth, 0x6D), Camera("pinhole", 0.0, false),
                  Camera("pinhole", -1.4, false)};
  const Eye second{GrayFrame(kWidth + 3, 0x33), GrayFrame(kWidth + 3, 0x91),
                   Camera("pinhole", 0.0, true), Camera("pinhole", -2.2, true)};

  const auto alone_a = ExecuteRow(first, "pinhole");
  const auto alone_b = ExecuteRow(second, "pinhole");
  REQUIRE((alone_a.size() == 6));
  REQUIRE((alone_b.size() == 6));
  CHECK((alone_a[0] != alone_b[0]));
  CHECK((alone_a[1] != alone_b[1]));

  const auto together = ExecuteTwoRows(first, second, "pinhole");
  REQUIRE((together.size() == 4));
  CHECK((together[0] == alone_a[0]));
  CHECK((together[1] == alone_a[1]));
  CHECK((together[2] == alone_b[0]));
  CHECK((together[3] == alone_b[1]));
}
