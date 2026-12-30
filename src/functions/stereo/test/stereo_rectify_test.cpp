#include "duckdb/hyleon/functions/stereo/stereo_rectify.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon/functions/image/image_decode.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/image_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::image {}
using namespace duckdb::hyleon::functions::image;
namespace duckdb::hyleon::functions::stereo {}
using namespace duckdb::hyleon::functions::stereo;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ImageFrame;

void MatVec(std::span<const double, 9> M, std::span<const double, 3> v, std::span<double, 3> o) {
  for (int i = 0; i < 3; i++) {
    o[i] = M[i * 3 + 0] * v[0] + M[i * 3 + 1] * v[1] + M[i * 3 + 2] * v[2];
  }
}

std::pair<double, double> Project(std::span<const double, 12> P, std::span<const double, 3> X) {
  double const hx = P[0] * X[0] + P[1] * X[1] + P[2] * X[2] + P[3];
  double const hy = P[4] * X[0] + P[5] * X[1] + P[6] * X[2] + P[7];
  double const hz = P[8] * X[0] + P[9] * X[1] + P[10] * X[2] + P[11];
  return {hx / hz, hy / hz};
}

TEST_CASE("stereo rectify gives horizontal epipolar lines", "[stereo_rectify]") {
  std::array<double, 9> K1 = {420, 0, 320, 0, 420, 240, 0, 0, 1};
  std::array<double, 9> K2 = {415, 0, 315, 0, 415, 235, 0, 0, 1};
  double const ang = 0.035;
  std::array<double, 9> R = {cos(ang), 0, sin(ang), 0, 1, 0, -sin(ang), 0, cos(ang)};
  std::array<double, 3> T = {-0.06, 0.002, -0.001};
  auto r = duckdb::hyleon::functions::stereo::StereoRectifyPinhole(
      K1, K2, R, T, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480));

  REQUIRE((std::abs(r.focal - 417.5) < 1e-9));
  double const baseline = duckdb::hyleon::functions::stereo::Norm3(T[0], T[1], T[2]);
  REQUIRE((std::abs(r.P2[3] - (-r.focal * baseline)) < 1e-9));

  std::array<double, 3> X = {0.2, -0.1, 1.0};
  std::array<double, 3> Xr{};
  MatVec(R, X, Xr);
  Xr[0] += T[0];
  Xr[1] += T[1];
  Xr[2] += T[2];
  std::array<double, 3> Xr1{};
  std::array<double, 3> Xr2{};
  MatVec(r.R1, X, Xr1);
  MatVec(r.R2, Xr, Xr2);
  auto p1 = Project(r.P1, Xr1);
  auto p2 = Project(r.P2, Xr2);
  REQUIRE((std::abs(p1.second - p2.second) < 1e-9));
}

TEST_CASE("undistort rectify map keeps the principal point fixed", "[stereo_rectify]") {
  std::array<double, 9> K = {420, 0, 320, 0, 420, 240, 0, 0, 1};
  std::array<double, 5> D = {0.05, -0.02, 0.001, 0.0005, 0.0};
  std::array<double, 9> R = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  std::array<double, 12> P = {420, 0, 320, 0, 0, 420, 240, 0, 0, 0, 1, 0};
  duckdb::hyleon::functions::stereo::RectificationMaps maps;
  duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
      {K, D, R, P}, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480), maps);
  REQUIRE((std::abs(maps.x[240 * 640 + 320] - 320.0F) < 1e-3F));
  REQUIRE((std::abs(maps.y[240 * 640 + 320] - 240.0F) < 1e-3F));
}

TEST_CASE("fisheye equidistant projection matches reference", "[stereo_rectify]") {
  std::array<double, 9> K = {420, 0, 320, 0, 420, 240, 0, 0, 1};
  std::array<double, 4> D = {0.05, -0.02, 0.001, 0.0005};
  double u = NAN;
  double v = NAN;
  duckdb::hyleon::functions::stereo::DistortFisheye(0.1, 0.2, K, D, u, v);
  REQUIRE((std::abs(u - 361.418331481) < 1e-6));
  REQUIRE((std::abs(v - 322.836662962) < 1e-6));
}

TEST_CASE("fisheye and radtan maps differ under nonzero distortion", "[stereo_rectify]") {
  std::array<double, 9> K = {420, 0, 320, 0, 420, 240, 0, 0, 1};
  std::array<double, 5> D = {0.05, -0.02, 0.001, 0.0005, 0.0};
  std::array<double, 9> R = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  std::array<double, 12> P = {420, 0, 320, 0, 0, 420, 240, 0, 0, 0, 1, 0};
  duckdb::hyleon::functions::stereo::RectificationMaps default_maps;
  duckdb::hyleon::functions::stereo::RectificationMaps radtan_maps;
  duckdb::hyleon::functions::stereo::RectificationMaps fisheye_maps;
  duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
      {K, D, R, P}, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480), default_maps);
  duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
      {K, D, R, P}, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480), radtan_maps,
      duckdb::hyleon::functions::stereo::DistortionModel::RADTAN);
  duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
      {K, D, R, P}, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480), fisheye_maps,
      duckdb::hyleon::functions::stereo::DistortionModel::FISHEYE);

  const int pixel = 300 * 640 + 200;
  REQUIRE((std::abs(default_maps.x[pixel] - radtan_maps.x[pixel]) < 1e-6F));
  REQUIRE((std::abs(default_maps.y[pixel] - radtan_maps.y[pixel]) < 1e-6F));
  REQUIRE((std::abs(radtan_maps.x[pixel] - fisheye_maps.x[pixel]) > 0.5F));
  REQUIRE((std::abs(radtan_maps.y[pixel] - fisheye_maps.y[pixel]) > 0.5F));
}

TEST_CASE("fisheye map matches the equidistant reference", "[stereo_rectify]") {
  std::array<double, 9> K = {420, 0, 320, 0, 420, 240, 0, 0, 1};
  std::array<double, 5> D = {0.05, -0.02, 0.001, 0.0005, 0.0};
  std::array<double, 4> D4 = {0.05, -0.02, 0.001, 0.0005};
  std::array<double, 9> R = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  std::array<double, 12> P = {420, 0, 320, 0, 0, 420, 240, 0, 0, 0, 1, 0};
  duckdb::hyleon::functions::stereo::RectificationMaps maps;
  duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
      {K, D, R, P}, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480), maps,
      duckdb::hyleon::functions::stereo::DistortionModel::FISHEYE);

  for (int v = 60; v < 480; v += 120) {
    for (int u = 80; u < 640; u += 160) {
      double ref_u = NAN;
      double ref_v = NAN;
      duckdb::hyleon::functions::stereo::DistortFisheye((u - P[2]) / P[0], (v - P[6]) / P[5], K, D4,
                                                        ref_u, ref_v);
      REQUIRE((std::abs(maps.x[v * 640 + u] - ref_u) < 1e-3));
      REQUIRE((std::abs(maps.y[v * 640 + u] - ref_v) < 1e-3));
    }
  }
}

}

TEST_CASE("the relative pose comes out of the projection matrices", "[stereo_rectify]") {
  const double f = 746.587;
  const double cx = 959.5;
  const double cy = 599.5;
  const double baseline = 0.060103;
  const std::array<double, 12> P1 = {f, 0, cx, 0, 0, f, cy, 0, 0, 0, 1, 0};
  const std::array<double, 12> P2 = {f, 0, cx, -f * baseline, 0, f, cy, 0, 0, 0, 1, 0};

  const auto pose = duckdb::hyleon::functions::stereo::RelativePoseFromProjection(P1, P2);
  REQUIRE((std::abs(pose.R[0] - 1.0) < 1e-12));
  REQUIRE((std::abs(pose.R[4] - 1.0) < 1e-12));
  REQUIRE((std::abs(pose.R[8] - 1.0) < 1e-12));
  REQUIRE((std::abs(pose.R[1]) < 1e-12));
  REQUIRE((std::abs(pose.T[0] - (-baseline)) < 1e-12));
  REQUIRE((std::abs(pose.T[1]) < 1e-12));
  REQUIRE((std::abs(pose.T[2]) < 1e-12));
}

namespace {

auto JpegImage(int32_t width, int32_t height, const std::string& data) {
  return ImageFrame(width, height, 0, "jpeg", data);
}

duckdb::hyleon::types::CameraInfoValue Camera(double baseline) {
  duckdb::hyleon::types::CameraInfoValue camera;
  camera.width = 32;
  camera.height = 32;
  camera.k = {400, 0, 16, 0, 400, 16, 0, 0, 1};
  camera.p = {400, 0, 16, baseline, 0, 400, 16, 0, 0, 0, 1, 0};
  return camera;
}

std::string RowOf(duckdb::QueryResult& result) {
  auto chunk = result.Fetch();
  REQUIRE(chunk);
  REQUIRE((chunk->size() == 1));
  std::string row;
  for (duckdb::idx_t column = 0; column < chunk->ColumnCount(); column++) {
    row.append(chunk->GetValue(column, 0).ToString());
    row.push_back(' ');
  }
  return row;
}

std::string ExecuteError(duckdb::PreparedStatement& statement,
                         const duckdb::hyleon::types::ImageValue& image,
                         const duckdb::hyleon::types::CameraInfoValue& left_camera,
                         const duckdb::hyleon::types::CameraInfoValue& right_camera) {
  const auto wrapped = duckdb::hyleon::types::MakeImage(image);
  try {
    const auto result =
        statement.Execute(wrapped, wrapped, duckdb::hyleon::types::MakeCameraInfo(left_camera),
                          duckdb::hyleon::types::MakeCameraInfo(right_camera));
    if (!result->HasError()) {
      return {};
    }
    return result->GetError();
  } catch (const std::exception& error) {
    return error.what();
  }
}

void RequireInvalidInput(const std::string& message, const std::string& expected) {
  REQUIRE((message.rfind("Invalid Input Error", 0) == 0));
  REQUIRE((message.find(expected) != std::string::npos));
}

duckdb::unique_ptr<duckdb::PreparedStatement> RectifyStatement(duckdb::Connection& session) {
  auto statement = session.Prepare("SELECT stereo_rectify($1, $2, $3, $4, 'pinhole') AS pair");
  REQUIRE((!statement->HasError()));
  return statement;
}

}

TEST_CASE("stereo_rectify checks a compressed frame against its declared size",
          "[stereo_rectify]") {
  const auto jpeg = duckdb::hyleon::functions::image::ResizeEncodedImage(SampleJpeg(), {32, 85});

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto statement = session.Prepare(
      "SELECT pair.left_rect.width, pair.left_rect.height, octet_length(pair.left_rect.data) "
      "FROM (SELECT stereo_rectify($1, $2, $3, $4, 'pinhole') AS pair) AS t");
  REQUIRE((!statement->HasError()));

  const auto rectified =
      statement->Execute(duckdb::hyleon::types::MakeImage(JpegImage(32, 32, jpeg)),
                         duckdb::hyleon::types::MakeImage(JpegImage(32, 32, jpeg)),
                         duckdb::hyleon::types::MakeCameraInfo(Camera(0)),
                         duckdb::hyleon::types::MakeCameraInfo(Camera(-24)));
  if (rectified->HasError()) {
    FAIL(rectified->GetError());
  }
  REQUIRE((RowOf(*rectified) == "32 32 1024 "));

  const auto message = ExecuteError(*statement, JpegImage(640, 480, jpeg), Camera(0), Camera(-24));
  REQUIRE((message.find("declares 640 x 480") != std::string::npos));
  REQUIRE((message.find("decodes to 32 x 32") != std::string::npos));
}

TEST_CASE("stereo_rectify rejects an invalid calibration", "[stereo_rectify]") {
  using Calibration = duckdb::hyleon::types::CameraInfoValue;
  struct Rejection {
    const char* name;
    void (*break_calibration)(Calibration& left, Calibration& right);
    const char* expected;
  };
  const std::array<Rejection, 8> rejections = {{
      {"left camera k[0]", [](Calibration& left, Calibration&) { left.k[0] = 0; },
       "left camera k focal length must be positive"},
      {"right camera k[4]", [](Calibration&, Calibration& right) { right.k[4] = 0; },
       "right camera k focal length must be positive"},
      {"identical projection matrices", [](Calibration&, Calibration& right) { right = Camera(0); },
       "stereo baseline must be positive"},
      {"NaN in k", [](Calibration& left, Calibration&) { left.k[2] = NAN; },
       "left camera k must be finite"},
      {"infinity in p", [](Calibration&, Calibration& right) { right.p[3] = INFINITY; },
       "right camera p must be finite"},
      {"NaN in d", [](Calibration& left, Calibration&) { left.d = {NAN, 0, 0, 0, 0}; },
       "left camera d must be finite"},
      {"left camera k",
       [](Calibration& left, Calibration&) { left.k = {400, 100, 16, 0, 400, 16, 400, 500, 32}; },
       "left camera k must be invertible"},
      {"right camera p",
       [](Calibration&, Calibration& right) {
         right.p = {400, 100, 16, 0, 0, 400, 16, 0, 400, 500, 32, 1};
       },
       "right camera p must be invertible"},
  }};

  const auto jpeg = duckdb::hyleon::functions::image::ResizeEncodedImage(SampleJpeg(), {32, 85});
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto statement = RectifyStatement(session);

  for (const auto& rejection : rejections) {
    INFO(rejection.name);
    auto left = Camera(0);
    auto right = Camera(-24);
    rejection.break_calibration(left, right);
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), left, right),
                        rejection.expected);
  }
}

TEST_CASE("stereo_rectify rejects a non-positive focal length", "[stereo_rectify]") {
  const auto jpeg = duckdb::hyleon::functions::image::ResizeEncodedImage(SampleJpeg(), {32, 85});

  EngineFixture fixture;
  auto statement =
      fixture.Session().Prepare("SELECT stereo_rectify($1, $2, $3, $4, 'pinhole') AS pair");
  REQUIRE((!statement->HasError()));

  SECTION("left camera k[0]") {
    auto left = Camera(0);
    left.k[0] = 0;
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), left, Camera(-24)),
                        "left camera k focal length must be positive");
  }

  SECTION("right camera k[4]") {
    auto right = Camera(-24);
    right.k[4] = 0;
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), Camera(0), right),
                        "right camera k focal length must be positive");
  }
}

TEST_CASE("stereo_rectify rejects a zero baseline", "[stereo_rectify]") {
  const auto jpeg = duckdb::hyleon::functions::image::ResizeEncodedImage(SampleJpeg(), {32, 85});

  EngineFixture fixture;
  auto statement =
      fixture.Session().Prepare("SELECT stereo_rectify($1, $2, $3, $4, 'pinhole') AS pair");
  REQUIRE((!statement->HasError()));

  SECTION("identical projection matrices") {
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), Camera(0), Camera(0)),
                        "stereo baseline must be positive");
  }
}

TEST_CASE("stereo_rectify rejects a non-finite calibration", "[stereo_rectify]") {
  const auto jpeg = duckdb::hyleon::functions::image::ResizeEncodedImage(SampleJpeg(), {32, 85});

  EngineFixture fixture;
  auto statement =
      fixture.Session().Prepare("SELECT stereo_rectify($1, $2, $3, $4, 'pinhole') AS pair");
  REQUIRE((!statement->HasError()));

  SECTION("NaN in k") {
    auto left = Camera(0);
    left.k[2] = NAN;
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), left, Camera(-24)),
                        "left camera k must be finite");
  }

  SECTION("infinity in p") {
    auto right = Camera(-24);
    right.p[3] = INFINITY;
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), Camera(0), right),
                        "right camera p must be finite");
  }

  SECTION("NaN in d") {
    auto left = Camera(0);
    left.d = {NAN, 0, 0, 0, 0};
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), left, Camera(-24)),
                        "left camera d must be finite");
  }
}

TEST_CASE("stereo_rectify rejects a singular calibration matrix", "[stereo_rectify]") {
  const auto jpeg = duckdb::hyleon::functions::image::ResizeEncodedImage(SampleJpeg(), {32, 85});

  EngineFixture fixture;
  auto statement =
      fixture.Session().Prepare("SELECT stereo_rectify($1, $2, $3, $4, 'pinhole') AS pair");
  REQUIRE((!statement->HasError()));

  SECTION("left camera k") {
    auto left = Camera(0);
    left.k = {400, 100, 16, 0, 400, 16, 400, 500, 32};
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), left, Camera(-24)),
                        "left camera k must be invertible");
  }

  SECTION("right camera p") {
    auto right = Camera(-24);
    right.p = {400, 100, 16, 0, 0, 400, 16, 0, 400, 500, 32, 1};
    RequireInvalidInput(ExecuteError(*statement, JpegImage(32, 32, jpeg), Camera(0), right),
                        "right camera p must be invertible");
  }
}

TEST_CASE("the rectification helpers reject degenerate geometry", "[stereo_rectify]") {
  const std::array<double, 9> K = {420, 0, 320, 0, 420, 240, 0, 0, 1};
  const std::array<double, 9> R = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  const std::array<double, 12> P = {420, 0, 320, 0, 0, 420, 240, 0, 0, 0, 1, 0};
  const std::array<double, 5> D = {0, 0, 0, 0, 0};

  SECTION("zero baseline") {
    const std::array<double, 3> T = {0, 0, 0};
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::stereo::StereoRectifyPinhole(
                          K, K, R, T, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480)),
                      std::invalid_argument);
  }

  SECTION("baseline along the optical axis") {
    const std::array<double, 3> T = {0, 0, 0.1};
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::stereo::StereoRectifyPinhole(
                          K, K, R, T, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480)),
                      std::invalid_argument);
  }

  SECTION("zero focal length") {
    const std::array<double, 9> zero_focal = {0, 0, 320, 0, 0, 240, 0, 0, 1};
    const std::array<double, 3> T = {-0.06, 0, 0};
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::stereo::StereoRectifyPinhole(
                          zero_focal, zero_focal, R, T,
                          duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480)),
                      std::invalid_argument);
  }

  SECTION("non-finite intrinsics") {
    const std::array<double, 9> nan_focal = {420, 0, NAN, 0, 420, 240, 0, 0, 1};
    const std::array<double, 3> T = {-0.06, 0, 0};
    REQUIRE_THROWS_AS(
        duckdb::hyleon::functions::stereo::StereoRectifyPinhole(
            nan_focal, K, R, T, duckdb::hyleon::functions::stereo::MakeStereoSize(640, 480)),
        std::invalid_argument);
  }

  SECTION("singular matrix to invert") {
    const std::array<double, 9> singular = {1, 2, 3, 2, 4, 6, 0, 0, 1};
    std::array<double, 9> inverse{};
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::stereo::Inv3(singular, inverse),
                      std::invalid_argument);
  }

  SECTION("singular rectified projection") {
    const std::array<double, 12> singular_p = {1, 2, 3, 0, 2, 4, 6, 0, 0, 0, 1, 0};
    duckdb::hyleon::functions::stereo::RectificationMaps maps;
    REQUIRE_THROWS_AS(
        duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
            {K, D, R, singular_p}, duckdb::hyleon::functions::stereo::MakeStereoSize(8, 8), maps),
        std::invalid_argument);
  }

  SECTION("non-finite map coordinates") {
    const std::array<double, 5> huge_distortion = {1e308, 0, 0, 0, 0};
    duckdb::hyleon::functions::stereo::RectificationMaps maps;
    REQUIRE_THROWS_AS(duckdb::hyleon::functions::stereo::InitUndistortRectifyMap(
                          {K, huge_distortion, R, P},
                          duckdb::hyleon::functions::stereo::MakeStereoSize(8, 8), maps),
                      std::invalid_argument);
  }
}
