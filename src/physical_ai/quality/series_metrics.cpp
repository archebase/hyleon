#include "series_metrics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "frame_rate.hpp"

namespace duckdb {

using physical_ai::FrameRateFromIntervals;
using physical_ai::FrameRateFromSpan;
using physical_ai::FrameRateFromSpanNs;
using physical_ai::MedianInterval;
using physical_ai::TimeSpan;

namespace {

constexpr size_t kQuantileSortThreshold = 2048;

bool IsNan(double value) {
  return std::isnan(value);
}

bool NearlyEqual(double left, double right) {
  if (IsNan(left) || IsNan(right)) {
    return IsNan(left) && IsNan(right);
  }
  return std::fabs(left - right) <= kDuplicateAtol + kDuplicateRtol * std::fabs(right);
}

double WideDifference(int64_t minuend, int64_t subtrahend) {
  int64_t exact = 0;
  if (!__builtin_sub_overflow(minuend, subtrahend, &exact)) {
    return static_cast<double>(exact);
  }
  const bool negative = minuend < subtrahend;
  const uint64_t magnitude =
      negative ? static_cast<uint64_t>(subtrahend) - static_cast<uint64_t>(minuend)
               : static_cast<uint64_t>(minuend) - static_cast<uint64_t>(subtrahend);
  const auto wide = static_cast<double>(magnitude);
  return negative ? -wide : wide;
}

int64_t RangeSpanNs(int64_t start_ns, int64_t end_ns) {
  int64_t span = 0;
  if (__builtin_sub_overflow(end_ns, start_ns, &span)) {
    throw InvalidInputException(
        "sample_rate_stats: %lld ns to %lld ns is more than %lld ns, the longest span a BIGINT "
        "carries",
        start_ns, end_ns, std::numeric_limits<int64_t>::max());
  }
  return span;
}

int64_t SaturatedAdd(int64_t left, int64_t right) {
  int64_t sum = 0;
  if (__builtin_add_overflow(left, right, &sum)) {
    return std::numeric_limits<int64_t>::max();
  }
  return sum;
}

bool ExceedsGap(int64_t higher, int64_t lower, int64_t gap) {
  return higher > SaturatedAdd(lower, gap);
}

int64_t ClampedInt64(double value, int64_t minimum) {
  if (std::isnan(value) || value <= static_cast<double>(minimum)) {
    return minimum;
  }
  constexpr auto kMaximum = static_cast<double>(std::numeric_limits<int64_t>::max());
  if (value >= kMaximum) {
    return std::numeric_limits<int64_t>::max();
  }
  return static_cast<int64_t>(value);
}

std::vector<std::pair<size_t, size_t>> MonotonicRanges(const std::vector<int64_t>& values,
                                                       bool split_on_wide_gap, int64_t max_gap_ns) {
  std::vector<std::pair<size_t, size_t>> ranges;
  if (values.empty()) {
    return ranges;
  }
  size_t start = 0;
  for (size_t index = 0; index + 1 < values.size(); index++) {
    const auto current = values[index];
    const auto next = values[index + 1];
    const bool broken =
        next <= current || (split_on_wide_gap && ExceedsGap(next, current, max_gap_ns));
    if (broken) {
      ranges.emplace_back(start, index + 1);
      start = index + 1;
    }
  }
  ranges.emplace_back(start, values.size());
  return ranges;
}

double Interpolate(double lower_value, double upper_value, double fraction) {
  return lower_value + (upper_value - lower_value) * fraction;
}

std::vector<double> SelectQuantiles(const std::vector<double>& values, size_t count,
                                    const std::vector<double>& qs) {
  const bool sort_all = count <= kQuantileSortThreshold;
  std::vector<double> ordered(values);
  // NaN has no position under the default comparison; order it after every
  // number so sorting and nth_element agree across standard library
  // implementations.
  const auto less = [](double left, double right) {
    if (std::isnan(left)) {
      return false;
    }
    if (std::isnan(right)) {
      return true;
    }
    return left < right;
  };
  if (sort_all) {
    std::sort(ordered.begin(), ordered.end(), less);
  }
  std::vector<double> result;
  result.reserve(qs.size());
  std::vector<size_t> visited;
  for (const double q : qs) {
    const double position = static_cast<double>(count - 1) * q;
    const auto lower = static_cast<size_t>(std::floor(position));
    const auto upper = static_cast<size_t>(std::ceil(position));
    const double fraction = position - static_cast<double>(lower);
    if (!sort_all && std::find(visited.begin(), visited.end(), upper) == visited.end()) {
      const auto at = ordered.begin() + static_cast<std::ptrdiff_t>(upper);
      std::nth_element(ordered.begin(), at, ordered.end(), less);
      visited.push_back(upper);
    }
    if (fraction == 0.0) {
      result.push_back(ordered[upper]);
      continue;
    }
    const double lower_value =
        sort_all ? ordered[lower]
                 : *std::max_element(ordered.begin(),
                                     ordered.begin() + static_cast<std::ptrdiff_t>(upper), less);
    result.push_back(Interpolate(lower_value, ordered[upper], fraction));
  }
  return result;
}

}

double Quantile(const std::vector<double>& values, double q) {
  if (values.empty()) {
    return kQualityNan;
  }
  return Quantiles(values, {q}).front();
}

std::vector<double> Quantiles(const std::vector<double>& values, const std::vector<double>& qs) {
  std::vector<double> result(qs.size(), kQualityNan);
  const auto count = values.size();
  if (count == 0) {
    return result;
  }
  if (count == 1) {
    std::vector<double> repeated(qs.size(), values[0]);
    return repeated;
  }
  return SelectQuantiles(values, count, qs);
}

FrameRateMetrics ComputeFrameRate(const std::vector<double>& timestamps,
                                  double outlier_tolerance_ratio) {
  FrameRateMetrics metrics;
  metrics.rows = static_cast<int64_t>(timestamps.size());
  if (timestamps.size() < 3) {
    return metrics;
  }
  std::vector<double> deltas(timestamps.size() - 1);
  for (size_t index = 0; index + 1 < timestamps.size(); index++) {
    deltas[index] = timestamps[index + 1] - timestamps[index];
  }
  std::vector<TimeSpan> intervals(deltas.size());
  for (size_t index = 0; index < deltas.size(); index++) {
    intervals[index] = TimeSpan::FromSeconds(deltas[index]);
  }
  const auto median_interval = MedianInterval(intervals);
  const double median = median_interval.Seconds();
  metrics.dt_median_s = median;
  metrics.fps_median = FrameRateFromIntervals(intervals);
  metrics.fps_effective =
      FrameRateFromSpan(static_cast<int64_t>(timestamps.size()),
                        TimeSpan::FromSeconds(timestamps.back() - timestamps.front()));
  if (median > 0) {
    size_t outliers = 0;
    for (const auto delta : deltas) {
      if (std::fabs(delta - median) / median > outlier_tolerance_ratio) {
        outliers++;
      }
    }
    metrics.dt_outlier_ratio = static_cast<double>(outliers) / static_cast<double>(deltas.size());
  } else {
    metrics.dt_outlier_ratio = 1.0;
  }
  return metrics;
}

TimestampAxisMetrics ComputeTimestampAxis(const std::vector<double>& timestamps,
                                          const std::vector<int64_t>& timestamp_ns,
                                          double tolerance_frame_ratio) {
  TimestampAxisMetrics metrics;
  metrics.rows = static_cast<int64_t>(timestamps.size());
  if (timestamps.size() < 2 || timestamp_ns.size() != timestamps.size()) {
    return metrics;
  }
  std::vector<double> deltas(timestamps.size() - 1);
  for (size_t index = 0; index + 1 < timestamps.size(); index++) {
    deltas[index] = timestamps[index + 1] - timestamps[index];
    if (deltas[index] <= 0) {
      metrics.non_monotonic++;
      if (metrics.first_non_monotonic < 0) {
        metrics.first_non_monotonic = static_cast<int64_t>(index);
      }
    }
    if (timestamp_ns[index + 1] <= timestamp_ns[index]) {
      metrics.ns_regressions++;
    }
  }
  std::vector<TimeSpan> intervals(deltas.size());
  for (size_t index = 0; index < deltas.size(); index++) {
    intervals[index] = TimeSpan::FromSeconds(deltas[index]);
  }
  metrics.fps = FrameRateFromIntervals(intervals);
  const double tolerance_s = metrics.fps > 0 ? tolerance_frame_ratio / metrics.fps : 0.0;
  metrics.tolerance_ms = tolerance_s * 1000.0;
  std::vector<double> deviations(timestamps.size());
  const double time_origin = timestamps.front();
  const auto ns_origin = timestamp_ns.front();
  for (size_t index = 0; index < timestamps.size(); index++) {
    const double seconds = timestamps[index] - time_origin;
    const double nanoseconds = WideDifference(timestamp_ns[index], ns_origin) / 1e9;
    deviations[index] = std::fabs(seconds - nanoseconds);
    if (deviations[index] > tolerance_s) {
      metrics.over_tolerance++;
    }
  }
  metrics.max_deviation_ms = *std::max_element(deviations.begin(), deviations.end()) * 1000.0;
  metrics.p99_deviation_ms = Quantile(deviations, 0.99) * 1000.0;
  return metrics;
}

StereoSyncMetrics ComputeStereoSync(const std::vector<int64_t>& left_ns,
                                    const std::vector<int64_t>& right_ns) {
  StereoSyncMetrics metrics;
  const auto count = std::min(left_ns.size(), right_ns.size());
  metrics.rows = static_cast<int64_t>(count);
  if (count == 0) {
    return metrics;
  }
  std::vector<double> deltas_ms(count);
  double worst = -1;
  for (size_t index = 0; index < count; index++) {
    const double delta = std::fabs(WideDifference(left_ns[index], right_ns[index])) / 1e6;
    deltas_ms[index] = delta;
    if (delta > worst) {
      worst = delta;
      metrics.worst_frame_index = static_cast<int64_t>(index);
    }
  }
  const auto tails = Quantiles(deltas_ms, {0.50, 0.95});
  metrics.p50_ms = tails[0];
  metrics.p95_ms = tails[1];
  metrics.max_ms = worst;
  return metrics;
}

FrameIndexMetrics ComputeFrameIndex(const std::vector<int64_t>& frame_index,
                                    const std::vector<int64_t>& source_frame_index,
                                    bool has_source) {
  FrameIndexMetrics metrics;
  metrics.rows = static_cast<int64_t>(frame_index.size());
  metrics.has_source = has_source;
  for (size_t index = 0; index < frame_index.size(); index++) {
    if (frame_index[index] != static_cast<int64_t>(index)) {
      metrics.frame_index_mismatches++;
      if (metrics.first_bad_frame < 0) {
        metrics.first_bad_frame = static_cast<int64_t>(index);
      }
    }
  }
  if (!has_source) {
    return metrics;
  }
  const auto count = std::min(frame_index.size(), source_frame_index.size());
  for (size_t index = 0; index < count; index++) {
    if (source_frame_index[index] != static_cast<int64_t>(index)) {
      metrics.source_frame_index_mismatches++;
      if (metrics.first_bad_source_frame < 0) {
        metrics.first_bad_source_frame = static_cast<int64_t>(index);
      }
    }
  }
  return metrics;
}

ImuRateMetrics ComputeImuRate(const std::vector<int64_t>& timestamps_ns, double nominal_hz) {
  if (!std::isfinite(nominal_hz) || nominal_hz <= 0) {
    throw InvalidInputException("sample_rate_stats needs a finite positive nominal_hz, %f given",
                                nominal_hz);
  }
  ImuRateMetrics metrics;
  metrics.samples = static_cast<int64_t>(timestamps_ns.size());
  std::vector<double> positive_deltas;
  for (size_t index = 0; index + 1 < timestamps_ns.size(); index++) {
    const auto current = timestamps_ns[index];
    const auto next = timestamps_ns[index + 1];
    if (next > current) {
      positive_deltas.push_back(WideDifference(next, current));
    }
  }
  if (positive_deltas.empty()) {
    return metrics;
  }
  const double median_delta = Quantile(positive_deltas, 0.5);
  const auto max_gap = ClampedInt64(median_delta * 10.0, 1);
  const auto ranges = MonotonicRanges(timestamps_ns, true, max_gap);
  metrics.ranges = static_cast<int64_t>(ranges.size());
  std::vector<std::pair<double, int64_t>> range_rates;
  double expected = 0;
  double missing = 0;
  for (const auto& range : ranges) {
    const auto start = range.first;
    const auto end = range.second;
    if (end - start < 2) {
      continue;
    }
    metrics.usable_ranges++;
    const auto intervals = static_cast<int64_t>(end - start - 1);
    const auto range_fps = FrameRateFromSpanNs(
        intervals + 1, RangeSpanNs(timestamps_ns[start], timestamps_ns[end - 1]));
    const double duration_s = static_cast<double>(intervals) / range_fps;
    if (range_fps > 0) {
      range_rates.emplace_back(range_fps, intervals);
    }
    const auto expected_intervals = ClampedInt64(std::nearbyint(duration_s * nominal_hz), 0);
    expected += static_cast<double>(expected_intervals);
    missing +=
        std::max(0.0, static_cast<double>(expected_intervals) - static_cast<double>(intervals));
  }
  if (range_rates.empty()) {
    return metrics;
  }
  std::vector<double> rates;
  rates.reserve(range_rates.size());
  for (const auto& rate : range_rates) {
    rates.push_back(rate.first);
  }
  const auto rate_bounds = Quantiles(rates, {0.0, 0.5, 1.0});
  metrics.measured_hz = rate_bounds[1];
  metrics.range_hz_min = rate_bounds[0];
  metrics.range_hz_max = rate_bounds[2];
  if (expected > 0) {
    metrics.missing_ratio = missing / expected;
  }
  return metrics;
}

void ThrowAdjacentDuplicateWidthMismatch(size_t expected_width, size_t actual_width) {
  throw InvalidInputException(
      "adjacent_duplicate_stats needs one width per input: first sample had %llu values, "
      "this one has %llu",
      expected_width, actual_width);
}

DuplicateMetrics ComputeAdjacentDuplicates(const std::vector<double>& samples, size_t width) {
  DuplicateMetrics metrics;
  if (width == 0) {
    return metrics;
  }
  if (samples.size() % width != 0) {
    ThrowAdjacentDuplicateWidthMismatch(width, samples.size());
  }
  metrics.rows = static_cast<int64_t>(samples.size() / width);
  if (metrics.rows <= 1) {
    return metrics;
  }
  metrics.adjacent_pairs = metrics.rows - 1;
  size_t duplicates = 0;
  for (size_t row = 0; row + 1 < static_cast<size_t>(metrics.rows); row++) {
    size_t open = 0;
    for (size_t column = 0; column < width; column++) {
      if (NearlyEqual(samples[row * width + column], samples[(row + 1) * width + column])) {
        open++;
      }
    }
    if (open == width) {
      duplicates++;
    }
  }
  metrics.duplicates = static_cast<int64_t>(duplicates);
  return metrics;
}

CoverageMetrics ComputeCoverage(const std::vector<int64_t>& timestamps_ns, int64_t window_start_ns,
                                int64_t window_end_ns) {
  CoverageMetrics metrics;
  metrics.samples = static_cast<int64_t>(timestamps_ns.size());
  const auto ranges = MonotonicRanges(timestamps_ns, false, 0);
  metrics.ranges = static_cast<int64_t>(ranges.size());
  if (ranges.empty()) {
    return metrics;
  }
  double best_head = 0;
  double best_tail = 0;
  bool found = false;
  for (const auto& range : ranges) {
    const auto head = std::max(0.0, WideDifference(timestamps_ns[range.first], window_start_ns));
    const auto tail = std::max(0.0, WideDifference(window_end_ns, timestamps_ns[range.second - 1]));
    if (!found || std::max(head, tail) < std::max(best_head, best_tail)) {
      best_head = head;
      best_tail = tail;
      found = true;
    }
  }
  metrics.head_gap_ms = best_head / 1e6;
  metrics.tail_gap_ms = best_tail / 1e6;
  return metrics;
}

StampSpreadMetrics ComputeStampSpread(const std::vector<StampSpreadRow>& rows,
                                      double tolerance_ms) {
  StampSpreadMetrics metrics;
  const double tolerance_ns = tolerance_ms * 1e6;
  std::vector<double> spreads_ms;
  for (const auto& row : rows) {
    int64_t low = 0;
    int64_t high = 0;
    int present = 0;
    const std::span<const int64_t> values(row.values);
    const std::span<const bool> present_flags(row.present);
    for (size_t role = 0; role < values.size(); role++) {
      if (!present_flags[role]) {
        continue;
      }
      if (present == 0) {
        low = values[role];
        high = values[role];
      } else {
        low = std::min(low, values[role]);
        high = std::max(high, values[role]);
      }
      present++;
    }
    if (present < 2) {
      continue;
    }
    const double spread_ns = WideDifference(high, low);
    if (spread_ns > tolerance_ns) {
      metrics.exceeded++;
    }
    spreads_ms.push_back(spread_ns / 1e6);
  }
  metrics.rows = static_cast<int64_t>(spreads_ms.size());
  if (spreads_ms.empty()) {
    return metrics;
  }
  const auto spread_bounds = Quantiles(spreads_ms, {0.95, 1.0});
  metrics.p95_spread_ms = spread_bounds[0];
  metrics.max_spread_ms = spread_bounds[1];
  return metrics;
}

StampSpreadMetrics ComputeStampSpread(const std::vector<int64_t>& video_ns,
                                      const std::vector<int64_t>& depth_ns,
                                      const std::vector<int64_t>& pose_ns, double tolerance_ms) {
  const auto count = std::max({video_ns.size(), depth_ns.size(), pose_ns.size()});
  std::vector<StampSpreadRow> rows(count);
  const std::array<const std::vector<int64_t>*, 3> roles = {&video_ns, &depth_ns, &pose_ns};
  for (size_t index = 0; index < count; index++) {
    for (size_t role = 0; role < roles.size(); role++) {
      const auto& role_values = *roles.at(role);
      if (index >= role_values.size() || role_values[index] == kMissingTimestamp) {
        continue;
      }
      std::span(rows[index].values)[role] = role_values[index];
      std::span(rows[index].present)[role] = true;
    }
  }
  return ComputeStampSpread(rows, tolerance_ms);
}

}
