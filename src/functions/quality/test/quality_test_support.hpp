#pragma once

#include "catch.hpp"
#include "duckdb/hyleon/functions/quality/series_metrics.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>
namespace duckdb::hyleon::functions::quality {}
using namespace duckdb::hyleon::functions::quality;

namespace hyleon::testing {

inline constexpr int64_t kInt64Min = std::numeric_limits<int64_t>::min();
inline constexpr int64_t kInt64Max = std::numeric_limits<int64_t>::max();
inline constexpr int64_t kOneSecondNs = 1000000000LL;
inline constexpr double kInt64SpanMs = 18446744073709.55;

inline Approx ExactDouble(double value) {
  return Approx(value).epsilon(1e-12);
}

inline Approx ExactDouble(int64_t value) {
  return ExactDouble(static_cast<double>(value));
}

inline std::vector<int64_t> RegularTimestamps(int64_t first_ns, int64_t step_ns, size_t count) {
  std::vector<int64_t> values;
  values.reserve(count);
  for (size_t index = 0; index < count; index++) {
    values.push_back(first_ns + static_cast<int64_t>(index) * step_ns);
  }
  return values;
}

inline std::vector<int64_t> RegularTimestamps(int64_t first_ns, size_t count) {
  return RegularTimestamps(first_ns, kOneSecondNs / 30, count);
}

inline void RequireMissingRatioNearOne(double missing_ratio) {
  INFO("missing_ratio: " << missing_ratio)
  REQUIRE(std::isfinite(missing_ratio));
  REQUIRE((missing_ratio > 0.99));
  REQUIRE((missing_ratio < 1.0));
}

struct TrajectoryFrames {
  std::vector<double> timestamps;
  std::vector<double> positions;
  std::vector<double> rotations;
};

inline std::vector<double> TrajectoryPositions(size_t frames) {
  std::vector<double> positions;
  positions.reserve(frames * 3);
  for (size_t index = 0; index < frames; index++) {
    positions.insert(positions.end(), {0.01 * static_cast<double>(index), 0.0, 0.0});
  }
  return positions;
}

inline std::vector<double> Quaternions(size_t frames, double step_radians) {
  std::vector<double> rotations;
  rotations.reserve(frames * 4);
  for (size_t index = 0; index < frames; index++) {
    const double angle = step_radians * static_cast<double>(index);
    rotations.insert(rotations.end(), {0.0, 0.0, std::sin(angle), std::cos(angle)});
  }
  return rotations;
}

inline std::vector<double> HandFrame(double tx, double ty) {
  std::vector<double> kp(63, 0.0);
  for (size_t j = 0; j < 21; j++) {
    kp[j * 3 + 0] = tx + static_cast<double>(j) * 0.003;
    kp[j * 3 + 1] = ty + static_cast<double>(j % 3) * 0.005;
    kp[j * 3 + 2] = static_cast<double>(j % 2) * 0.004;
  }
  return kp;
}

inline std::vector<double> HandFrames(const std::vector<double>& xs) {
  std::vector<double> kp;
  for (double const x : xs) {
    auto f = HandFrame(x, 0.0);
    kp.insert(kp.end(), f.begin(), f.end());
  }
  return kp;
}

inline std::vector<double> HandFrames(double first, double step, size_t count) {
  std::vector<double> xs;
  xs.reserve(count);
  for (size_t index = 0; index < count; index++) {
    xs.push_back(first + step * static_cast<double>(index));
  }
  return HandFrames(xs);
}

}
