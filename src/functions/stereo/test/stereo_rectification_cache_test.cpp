#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/testing/engine_fixture.hpp"
namespace duckdb::hyleon::functions::stereo {}
using namespace duckdb::hyleon::functions::stereo;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;

constexpr int32_t kWidth = 32;
constexpr int32_t kHeight = 24;
constexpr int32_t kDistinctCalibrations = 12;
constexpr int32_t kTextureCount = 4;

enum class Texture : std::uint8_t { RAMP = 0, STEPS = 1, GRID = 2, BANDS = 3 };

struct RectifiedPair {
  std::vector<std::string> rows;
  std::string error;
};

duckdb::hyleon::types::ImageValue GrayFrame(int32_t width, int32_t height, Texture texture,
                                            int32_t shift) {
  duckdb::hyleon::types::ImageValue image;
  image.width = width;
  image.height = height;
  image.step = width;
  image.encoding = "gray8";
  image.data.assign(static_cast<size_t>(width) * static_cast<size_t>(height), '\0');
  for (int32_t row = 0; row < height; row++) {
    for (int32_t column = 0; column < width; column++) {
      const int32_t x = column + shift;
      const int32_t y = row + shift;
      unsigned char value = 0;
      switch (texture) {
        case Texture::RAMP:
          value = static_cast<unsigned char>(x * 5 + y * 3);
          break;
        case Texture::STEPS:
          value = static_cast<unsigned char>((x / 4 + y / 4) * 24);
          break;
        case Texture::GRID:
          value = static_cast<unsigned char>((x % 8 < 4) == (y % 8 < 4) ? 230 : 20);
          break;
        case Texture::BANDS:
          value = static_cast<unsigned char>(y * 9 + 15);
          break;
      }
      image.data[static_cast<size_t>(row) * static_cast<size_t>(width) +
                 static_cast<size_t>(column)] = static_cast<char>(value);
    }
  }
  return image;
}

duckdb::hyleon::types::CameraInfoValue Camera(int32_t index, bool right, int32_t width,
                                              int32_t height) {
  duckdb::hyleon::types::CameraInfoValue camera;
  camera.width = width;
  camera.height = height;
  camera.distortion_model = "pinhole";
  const double focal = 24.0 + static_cast<double>(index) * 1.75;
  const double cx = static_cast<double>(width) * 0.48 + static_cast<double>(index % 3) * 0.25;
  const double cy = static_cast<double>(height) * 0.48 + static_cast<double>(index % 2) * 0.25;
  const double baseline = right ? -0.25 - 0.01 * static_cast<double>(index) : 0.0;
  camera.k = {focal, 0, cx, 0, focal, cy, 0, 0, 1};
  camera.d = {0.01 + static_cast<double>(index) * 0.006, -0.004, 0.0002, 0.0, 0.0};
  camera.p = {focal, 0, cx, baseline, 0, focal, cy, 0, 0, 0, 1, 0};
  return camera;
}

std::vector<duckdb::Value> TextureImages(int32_t width, int32_t height, bool mirrored) {
  std::vector<duckdb::Value> values;
  for (int32_t index = 0; index < kDistinctCalibrations; index++) {
    const auto texture = static_cast<Texture>(index % kTextureCount);
    const int32_t shift = index / kTextureCount;
    values.push_back(duckdb::hyleon::types::MakeImage(
        GrayFrame(width, height, texture, mirrored ? shift + 2 : shift)));
  }
  return values;
}

std::vector<duckdb::Value> Cameras(int32_t width, int32_t height, bool right) {
  std::vector<duckdb::Value> values;
  int32_t index = 0;
  while (static_cast<int32_t>(values.size()) < kDistinctCalibrations) {
    values.push_back(duckdb::hyleon::types::MakeCameraInfo(Camera(index, right, width, height)));
    index++;
    if (!right && static_cast<int32_t>(values.size()) < kDistinctCalibrations) {
      values.push_back(values.front());
    }
  }
  return values;
}

std::vector<std::string> RowsOf(duckdb::QueryResult& result) {
  std::vector<std::string> rows;
  while (true) {
    auto chunk = result.Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    for (duckdb::idx_t row = 0; row < chunk->size(); row++) {
      std::string values;
      for (duckdb::idx_t column = 0; column < chunk->ColumnCount(); column++) {
        values.append(chunk->GetValue(column, row).ToString());
        values.push_back('|');
      }
      rows.push_back(values);
    }
  }
  return rows;
}

RectifiedPair Rectify(int32_t width, int32_t height, bool single_thread) {
  const auto* const query =
      "SELECT hex(pair.left_rect.data), hex(pair.right_rect.data) FROM (SELECT unnest($1) AS l, "
      "unnest($2) AS r, unnest($3) AS cl, unnest($4) AS cr, ROW_NUMBER() OVER () - 1 AS slot) "
      "AS rows, LATERAL (SELECT stereo_rectify(rows.l, rows.r, rows.cl, rows.cr, 'pinhole') AS "
      "pair) AS rectified ORDER BY rows.slot";
  RectifiedPair outcome;
  try {
    EngineFixture fixture;
    auto& session = fixture.Session();
    const auto applied = session.Query(single_thread ? "SET threads = 1" : "SET threads = 8");
    REQUIRE((!applied->HasError()));
    const auto prepared = session.Prepare(query);
    INFO((prepared->HasError() ? prepared->GetError() : std::string("ok")));
    REQUIRE((!prepared->HasError()));
    auto result = prepared->Execute(
        duckdb::Value::LIST(duckdb::hyleon::types::ImageType(),
                            TextureImages(width, height, false)),
        duckdb::Value::LIST(duckdb::hyleon::types::ImageType(), TextureImages(width, height, true)),
        duckdb::Value::LIST(duckdb::hyleon::types::CameraInfoType(), Cameras(width, height, false)),
        duckdb::Value::LIST(duckdb::hyleon::types::CameraInfoType(), Cameras(width, height, true)));
    if (result->HasError()) {
      outcome.error = result->GetError();
      return outcome;
    }
    outcome.rows = RowsOf(*result);
  } catch (const std::exception& error) {
    outcome.error = error.what();
  }
  return outcome;
}

const std::array<std::string_view, 12> kExpectedLeftPrefixes = {{
    "000000000000000000000000000000000000000000000000000000000000000000060",
    "000000061818181B30303030474848485C60606071787878859090909BA8A8A800000",
    "E6E6E6871414145EE6E6E6B21414142EE6E6E6E419141414C9E6E6E644141414E6E6E",
    "191919191919191919191919191919191919191919191919191919191919191921212",
    "0F14191E22272C31353A3F44484D52565B6065696E73777C81868A8F94999DA212171",
    "04181818182230303030404848484A5E60606067787878788590909090A3A8A813262",
    "E6E62F14141490E6E6E6A814141414D0E6E6E66B1414144DE6E6E6E625141414DBDA3",
    "2C2C2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2D2C2C34343",
    "1A1F24282D31363B3F44484D51565A5F63686C71757A7E83878C9095999EA3A71D222",
    "303034464848484858606060606B787878787D8F90909090A2A8A8A8A8B5C0C030303",
    "8183848679706F6E748D8D8E8E776A6A6A718F8E8E8D796D6E6F75878684837BE6E6E",
    "3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E3E45454",
}};

}

TEST_CASE("the rectification cache serves a batch of twelve calibrations",
          "[stereo_rectification]") {
  const auto single = Rectify(kWidth, kHeight, true);
  INFO(single.error);
  REQUIRE((single.error.empty()));
  REQUIRE((static_cast<int32_t>(single.rows.size()) == kDistinctCalibrations));

  std::vector<std::string> observed;
  observed.reserve(single.rows.size());
  for (const auto& row : single.rows) {
    observed.push_back(row.substr(0, 69));
  }
  CHECK((static_cast<int32_t>(observed.size()) == kDistinctCalibrations));
  for (size_t index = 0; index < observed.size() && index < kExpectedLeftPrefixes.size(); index++) {
    INFO(index);
    CHECK((std::string_view(observed[index]) == kExpectedLeftPrefixes.at(index)));
  }
}

TEST_CASE("the rectification cache repeats a calibration without rebuilding it",
          "[stereo_rectification]") {
  const auto first = Rectify(kWidth, kHeight, true);
  INFO(first.error);
  REQUIRE((first.error.empty()));

  const auto repeated = Rectify(kWidth, kHeight, true);
  INFO(repeated.error);
  REQUIRE((repeated.error.empty()));
  CHECK((repeated.rows == first.rows));

  const auto reshaped = Rectify(kWidth + 8, kHeight + 4, true);
  INFO(reshaped.error);
  REQUIRE((reshaped.error.empty()));

  const auto after_eviction = Rectify(kWidth, kHeight, true);
  INFO(after_eviction.error);
  REQUIRE((after_eviction.error.empty()));
  CHECK((after_eviction.rows == first.rows));
}

TEST_CASE("the rectification cache keeps eight threads in agreement with one",
          "[stereo_rectification]") {
  const auto single = Rectify(kWidth, kHeight, true);
  INFO(single.error);
  REQUIRE((single.error.empty()));

  for (int32_t attempt = 0; attempt < 4; attempt++) {
    const auto concurrent = Rectify(kWidth, kHeight, false);
    INFO(attempt);
    INFO(concurrent.error);
    REQUIRE((concurrent.error.empty()));
    REQUIRE((concurrent.rows == single.rows));
  }
}
