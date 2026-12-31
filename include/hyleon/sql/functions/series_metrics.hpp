#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace hyleon::sql {
using namespace ::duckdb;

inline constexpr double kQualityNan = std::numeric_limits<double>::quiet_NaN();
inline constexpr double kDuplicateRtol = 1e-5;
inline constexpr double kDuplicateAtol = 1e-8;

double Quantile(const std::vector<double>& values, double q);
std::vector<double> Quantiles(const std::vector<double>& values, const std::vector<double>& qs);

struct FrameRateMetrics {
  int64_t rows = 0;
  double dt_median_s = kQualityNan;
  double fps_median = kQualityNan;
  double fps_effective = kQualityNan;
  double dt_outlier_ratio = kQualityNan;
};

inline constexpr const char* kFrameRateFieldBasis =
    "Both fps fields are computed by frame_rate.hpp and are different measures of the same "
    "channel: fps_median (FrameRateFromIntervals) is 1 / median interval, the sample rate while "
    "the channel behaves; fps_effective (FrameRateFromSpan) is (N - 1) / span, the rate delivered "
    "end to end, lowered by every gap. They agree only on a regular channel, and dt_outlier_ratio "
    "says how far from that a series is. timestamp_axis_stats.fps is the same "
    "FrameRateFromIntervals value as fps_median. Code that needs a rate to divide by takes the "
    "median one.";
FrameRateMetrics ComputeFrameRate(const std::vector<double>& timestamps,
                                  double outlier_tolerance_ratio);

struct TimestampAxisMetrics {
  int64_t rows = 0;
  int64_t non_monotonic = 0;
  int64_t first_non_monotonic = -1;
  int64_t ns_regressions = 0;
  int64_t over_tolerance = 0;
  double fps = kQualityNan;
  double tolerance_ms = kQualityNan;
  double max_deviation_ms = kQualityNan;
  double p99_deviation_ms = kQualityNan;
};
TimestampAxisMetrics ComputeTimestampAxis(const std::vector<double>& timestamps,
                                          const std::vector<int64_t>& timestamp_ns,
                                          double tolerance_frame_ratio);

struct StereoSyncMetrics {
  int64_t rows = 0;
  int64_t worst_frame_index = -1;
  double p50_ms = kQualityNan;
  double p95_ms = kQualityNan;
  double max_ms = kQualityNan;
};
StereoSyncMetrics ComputeStereoSync(const std::vector<int64_t>& left_ns,
                                    const std::vector<int64_t>& right_ns);

struct FrameIndexMetrics {
  int64_t rows = 0;
  int64_t frame_index_mismatches = 0;
  int64_t source_frame_index_mismatches = 0;
  int64_t first_bad_frame = -1;
  int64_t first_bad_source_frame = -1;
  bool has_source = false;
};
FrameIndexMetrics ComputeFrameIndex(const std::vector<int64_t>& frame_index,
                                    const std::vector<int64_t>& source_frame_index,
                                    bool has_source);

struct ImuRateMetrics {
  int64_t samples = 0;
  int64_t ranges = 0;
  int64_t usable_ranges = 0;
  double measured_hz = kQualityNan;
  double range_hz_min = kQualityNan;
  double range_hz_max = kQualityNan;
  double missing_ratio = kQualityNan;
};
ImuRateMetrics ComputeImuRate(const std::vector<int64_t>& timestamps_ns, double nominal_hz);

struct DuplicateMetrics {
  int64_t rows = 0;
  int64_t adjacent_pairs = 0;
  int64_t duplicates = 0;
};
DuplicateMetrics ComputeAdjacentDuplicates(const std::vector<double>& samples, size_t width);
[[noreturn]] void ThrowAdjacentDuplicateWidthMismatch(size_t expected_width, size_t actual_width);

struct CoverageMetrics {
  int64_t samples = 0;
  int64_t ranges = 0;
  double head_gap_ms = kQualityNan;
  double tail_gap_ms = kQualityNan;
};
CoverageMetrics ComputeCoverage(const std::vector<int64_t>& timestamps_ns, int64_t window_start_ns,
                                int64_t window_end_ns);

struct StampSpreadMetrics {
  int64_t rows = 0;
  int64_t exceeded = 0;
  double max_spread_ms = kQualityNan;
  double p95_spread_ms = kQualityNan;
};
inline constexpr int64_t kMissingTimestamp = std::numeric_limits<int64_t>::min();
struct StampSpreadRow {
  std::array<int64_t, 3> values{};
  std::array<bool, 3> present{};
};
StampSpreadMetrics ComputeStampSpread(const std::vector<StampSpreadRow>& rows, double tolerance_ms);
StampSpreadMetrics ComputeStampSpread(const std::vector<int64_t>& video_ns,
                                      const std::vector<int64_t>& depth_ns,
                                      const std::vector<int64_t>& pose_ns, double tolerance_ms);

}
