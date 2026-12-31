#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace hyleon::sql {
using namespace ::duckdb;

inline constexpr double kMaxDt = 0.10;
inline constexpr double kReversalSpeed = 0.3;
inline constexpr double kNan = std::numeric_limits<double>::quiet_NaN();

inline constexpr std::array<std::array<int, 2>, 20> kHandEdges = {
    {{0, 1},   {1, 2},   {2, 3},  {3, 4},   {0, 5},   {5, 6},  {6, 7},
     {7, 8},   {0, 9},   {9, 10}, {10, 11}, {11, 12}, {0, 13}, {13, 14},
     {14, 15}, {15, 16}, {0, 17}, {17, 18}, {18, 19}, {19, 20}}};

struct HandSmoothnessRow {
  double max_residual = kNan;
  double mean_residual = kNan;
  double max_accel = kNan;
  double max_step = kNan;
  double max_speed = kNan;
  double wrist_jump = kNan;
  double shape_jump = kNan;
  double bone_max_change = kNan;
  double bone_mean_change = kNan;
  double reversal_ratio = kNan;
  double scale_ratio = kNan;
  double abnormal_015 = kNan;
  double abnormal_030 = kNan;
  double abnormal_060 = kNan;
  double recovery = kNan;
};

struct TrajectorySmoothnessRow {
  double speed = kNan;
  double cv_jump = kNan;
  double cv_jump_accel = kNan;
  double rot_deg = kNan;
  double rot_rate_dps = kNan;
  double rot_jump_dps2 = kNan;
  double se3_trans = kNan;
  double se3_rot_deg = kNan;
  double recovery = kNan;
};

std::vector<HandSmoothnessRow> HandSmoothness(const std::vector<double>& timestamps,
                                              const std::vector<double>& keypoints,
                                              const std::vector<bool>& valid);

std::vector<TrajectorySmoothnessRow> TrajectorySmoothness(const std::vector<double>& timestamps,
                                                          const std::vector<double>& positions,
                                                          const std::vector<double>& quaternions);

}
