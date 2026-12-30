#include "duckdb/hyleon/functions/quality/quality_metrics.hpp"

#include <cmath>
#include <utility>
#include <vector>
#include "catch.hpp"
#include "quality_test_support.hpp"

namespace duckdb::hyleon::functions::quality {
namespace {

using ::hyleon::testing::HandFrame;
using ::hyleon::testing::HandFrames;
using ::hyleon::testing::Quaternions;
using ::hyleon::testing::TrajectoryFrames;
using ::hyleon::testing::TrajectoryPositions;

TrajectoryFrames Trajectory(std::vector<double> timestamps, double step_radians) {
  const auto frames = timestamps.size();
  return TrajectoryFrames{std::move(timestamps), TrajectoryPositions(frames),
                          Quaternions(frames, step_radians)};
}

std::vector<double> CoveredHandValues(const std::vector<HandSmoothnessRow>& rows) {
  REQUIRE((rows.size() == 5));
  return {rows[0].max_speed,    rows[1].max_speed,    rows[1].max_step,  rows[2].max_speed,
          rows[2].max_accel,    rows[2].max_residual, rows[3].max_speed, rows[3].max_accel,
          rows[3].max_residual, rows[4].max_speed,    rows[4].max_accel, rows[4].max_residual};
}

void CheckNoInfiniteOrNegative(const std::vector<double>& values) {
  for (double const v : values) {
    REQUIRE(!std::isinf(v));
    REQUIRE((!(v < 0.0)));
  }
}

TEST_CASE("hand smoothness detects a translation jump", "[quality_metrics]") {
  INFO("a pure translation leaves the scale ratio at one and the shape unchanged");
  std::vector<double> const t = {0.0, 0.032, 0.064, 0.096};
  std::vector<bool> const valid = {true, true, true, true};
  std::vector<double> kp;
  auto add = [&](double x, double y) {
    auto f = HandFrame(x, y);
    kp.insert(kp.end(), f.begin(), f.end());
  };
  add(0.0, 0.0);
  add(0.01, 0.0);
  add(0.02, 0.05);
  add(0.03, 0.05);

  auto rows = HandSmoothness(t, kp, valid);
  REQUIRE((rows.size() == 4));
  REQUIRE((rows[2].max_residual > 1.0));
  REQUIRE((rows[2].shape_jump < 1e-9));
  REQUIRE((std::abs(rows[0].scale_ratio - 1.0) < 1e-9));
}

TEST_CASE("hand smoothness treats a long gap as a segment boundary", "[quality_metrics]") {
  INFO("the rows after a two hundred millisecond gap carry no residual");
  std::vector<double> const t = {0.0, 0.032, 0.064, 0.264, 0.296};
  std::vector<bool> const valid = {true, true, true, true, true};
  std::vector<double> kp;
  auto add = [&](double x) {
    auto f = HandFrame(x, 0.0);
    kp.insert(kp.end(), f.begin(), f.end());
  };
  add(0.0);
  add(0.01);
  add(0.02);
  add(0.03);
  add(0.04);
  auto rows = HandSmoothness(t, kp, valid);
  REQUIRE((rows.size() == 5));
  REQUIRE(std::isnan(rows[3].max_residual));
  REQUIRE(std::isnan(rows[4].max_residual));
}

TEST_CASE("trajectory smoothness reports speed and rotation", "[quality_metrics]") {
  INFO("a ten millimetre step over thirty two milliseconds sets the speed");
  const auto frames = Trajectory({0.0, 0.032, 0.064, 0.096}, 0.3);
  auto rows = TrajectorySmoothness(frames.timestamps, frames.positions, frames.rotations);
  REQUIRE((rows.size() == 4));
  REQUIRE((std::abs(rows[1].speed - (0.01 / 0.032)) < 1e-6));
  REQUIRE((rows[1].rot_deg > 0.0));
  REQUIRE((rows[2].cv_jump < 1e-9));
}

TEST_CASE("hand smoothness leaves recovery unset at the last window of a segment",
          "[quality_metrics]") {
  INFO("the last row of a segment has no following window to recover from");
  std::vector<double> const t = {0.0, 0.032, 0.064, 0.096};
  std::vector<bool> const valid = {true, true, true, true};
  std::vector<double> const kp = HandFrames({0.0, 0.01, 0.02, 0.03});

  auto rows = HandSmoothness(t, kp, valid);
  REQUIRE((rows.size() == 4));
  REQUIRE((std::abs(rows[2].recovery - 2.0) < 1e-6));
  REQUIRE(std::isnan(rows[3].recovery));
}

TEST_CASE("hand smoothness treats duplicate timestamps as a segment boundary",
          "[quality_metrics]") {
  INFO("a duplicated timestamp opens a new segment at the repeated row");
  std::vector<double> const t = {0.0, 0.032, 0.032, 0.064, 0.096};
  std::vector<bool> const valid = {true, true, true, true, true};
  std::vector<double> const kp = HandFrames({0.0, 0.01, 0.02, 0.03, 0.04});

  auto rows = HandSmoothness(t, kp, valid);
  REQUIRE((rows.size() == 5));
  REQUIRE(std::isnan(rows[1].max_speed));
  REQUIRE(std::isnan(rows[2].max_speed));
  REQUIRE(std::isnan(rows[2].max_accel));
  REQUIRE(std::isnan(rows[2].max_residual));
  REQUIRE((rows[3].max_speed > 0.0));
  REQUIRE((rows[4].max_residual >= 0.0));
  CheckNoInfiniteOrNegative(CoveredHandValues(rows));
}

TEST_CASE("hand smoothness treats timestamp reversal as a segment boundary", "[quality_metrics]") {
  INFO("a timestamp going backwards opens a new segment at the reversed row");
  std::vector<double> const t = {0.0, 0.032, 0.064, 0.016, 0.048, 0.080};
  std::vector<bool> const valid = {true, true, true, true, true, true};
  std::vector<double> const kp = HandFrames(0.0, 0.01, 6);

  auto rows = HandSmoothness(t, kp, valid);
  REQUIRE((rows.size() == 6));
  REQUIRE(std::isnan(rows[3].max_speed));
  REQUIRE(std::isnan(rows[3].max_accel));
  REQUIRE(std::isnan(rows[3].max_residual));
  REQUIRE((rows[2].max_speed > 0.0));
  REQUIRE((rows[5].max_speed > 0.0));
  REQUIRE((rows[5].max_residual >= 0.0));
  CheckNoInfiniteOrNegative(
      {rows[0].max_speed, rows[1].max_speed, rows[1].max_step, rows[2].max_speed, rows[2].max_accel,
       rows[2].max_residual, rows[3].max_speed, rows[3].max_accel, rows[3].max_residual,
       rows[4].max_speed, rows[5].max_speed, rows[5].max_accel, rows[5].max_residual});
}

TEST_CASE("trajectory smoothness treats duplicate timestamps as a segment boundary",
          "[quality_metrics]") {
  INFO("a duplicated timestamp leaves the motion rates of the row unset");
  const auto frames = Trajectory({0.0, 0.032, 0.032, 0.096}, 0.0);

  auto rows = TrajectorySmoothness(frames.timestamps, frames.positions, frames.rotations);
  REQUIRE((rows.size() == 4));
  REQUIRE(std::isnan(rows[2].speed));
  REQUIRE(std::isnan(rows[2].rot_rate_dps));
  REQUIRE(std::isnan(rows[2].cv_jump_accel));
  REQUIRE((std::abs(rows[1].speed - (0.01 / 0.032)) < 1e-6));
  REQUIRE((std::abs(rows[3].speed - (0.01 / 0.064)) < 1e-6));
  CheckNoInfiniteOrNegative({rows[1].speed, rows[1].rot_rate_dps, rows[2].speed,
                             rows[2].rot_rate_dps, rows[2].cv_jump_accel, rows[3].speed,
                             rows[3].rot_rate_dps});
}

TEST_CASE("trajectory smoothness treats timestamp reversal as a segment boundary",
          "[quality_metrics]") {
  INFO("a timestamp going backwards leaves the motion rates of the row unset");
  const auto frames = Trajectory({0.0, 0.032, 0.016, 0.048}, 0.0);

  auto rows = TrajectorySmoothness(frames.timestamps, frames.positions, frames.rotations);
  REQUIRE((rows.size() == 4));
  REQUIRE(std::isnan(rows[2].speed));
  REQUIRE(std::isnan(rows[2].rot_rate_dps));
  REQUIRE(std::isnan(rows[2].cv_jump));
  REQUIRE((std::abs(rows[1].speed - (0.01 / 0.032)) < 1e-6));
  REQUIRE((std::abs(rows[3].speed - (0.01 / 0.032)) < 1e-6));
  CheckNoInfiniteOrNegative({rows[1].speed, rows[1].rot_rate_dps, rows[2].speed,
                             rows[2].rot_rate_dps, rows[3].speed, rows[3].rot_rate_dps});
}

TEST_CASE("hand smoothness takes the scale reference from the finite frames only",
          "[quality_metrics]") {
  INFO("a frame outside the valid set contributes no scale to the reference");
  std::vector<double> const t = {0.0, 0.032, 0.064, 0.096};
  std::vector<double> kp;
  auto add = [&](double x) {
    auto f = HandFrame(x, 0.0);
    kp.insert(kp.end(), f.begin(), f.end());
  };
  add(0.0);
  add(0.01);
  add(0.02);
  add(0.03);
  std::vector<bool> const all_valid = {true, true, true, true};
  std::vector<bool> const one_invalid = {true, true, false, true};

  const auto complete = HandSmoothness(t, kp, all_valid);
  const auto partial = HandSmoothness(t, kp, one_invalid);
  REQUIRE((complete.size() == 4));
  REQUIRE((partial.size() == 4));
  REQUIRE(std::isnan(partial[2].scale_ratio));
  REQUIRE((partial[0].scale_ratio == Approx(complete[0].scale_ratio)));
  REQUIRE((partial[1].scale_ratio == Approx(complete[1].scale_ratio)));
  REQUIRE((partial[3].scale_ratio == Approx(complete[3].scale_ratio)));
}

TEST_CASE("trajectory smoothness leaves recovery unset at the last window of a segment",
          "[quality_metrics]") {
  INFO("the last row of a trajectory segment has no following window to recover from");
  const auto frames = Trajectory({0.0, 0.032, 0.064, 0.096}, 0.0);

  auto rows = TrajectorySmoothness(frames.timestamps, frames.positions, frames.rotations);
  REQUIRE((rows.size() == 4));
  REQUIRE((std::abs(rows[2].recovery - 2.0) < 1e-6));
  REQUIRE(std::isnan(rows[3].recovery));
}

}
}
