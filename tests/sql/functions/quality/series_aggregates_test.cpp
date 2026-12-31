#include "duckdb/common/exception.hpp"
#include "hyleon/sql/functions/aggregate_state_support.hpp"
#include "hyleon/sql/functions/series_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>
#include "catch.hpp"
#include "quality_test_support.hpp"

namespace hyleon::sql {

using duckdb::Allocator;
using duckdb::CastPointerToValue;
using duckdb::InvalidInputException;

namespace {

using ::hyleon::testing::ExactDouble;
using ::hyleon::testing::kInt64Max;
using ::hyleon::testing::kInt64Min;
using ::hyleon::testing::kOneSecondNs;
using ::hyleon::testing::RegularTimestamps;

TEST_CASE("quantile interpolates like numpy percentile", "[series_aggregates]") {
  INFO("even count interpolates between the middle samples");
  const std::vector<double> values = {1.0, 2.0, 3.0, 4.0};
  REQUIRE((Quantile(values, 0.5) == Approx(2.5)));
  REQUIRE((Quantile(values, 0.0) == Approx(1.0)));
  REQUIRE((Quantile(values, 1.0) == Approx(4.0)));
  REQUIRE((Quantile(values, 0.95) == Approx(3.85)));
  REQUIRE(std::isnan(Quantile({}, 0.5)));
}

TEST_CASE("frame rate reports the median and effective rate", "[series_aggregates]") {
  INFO("regular 30 fps samples stay inside the outlier tolerance");
  std::vector<double> timestamps = {0.0, 1.0 / 30, 2.0 / 30, 3.0 / 30};
  auto metrics = ComputeFrameRate(timestamps, 0.2);
  REQUIRE((metrics.rows == 4));
  REQUIRE((metrics.fps_median == Approx(30.0)));
  REQUIRE((metrics.fps_effective == Approx(30.0)));
  REQUIRE((metrics.dt_outlier_ratio == Approx(0.0)));

  INFO("a single stretched interval is reported as one outlier");
  timestamps = {0.0, 1.0 / 30, 2.0 / 30, 10.0 / 30};
  metrics = ComputeFrameRate(timestamps, 0.2);
  REQUIRE((metrics.dt_outlier_ratio == Approx(1.0 / 3.0)));

  INFO("two samples cannot produce a median");
  metrics = ComputeFrameRate({0.0, 1.0 / 30}, 0.2);
  REQUIRE((metrics.rows == 2));
  REQUIRE(std::isnan(metrics.fps_median));
}

TEST_CASE("timestamp axis compares the seconds axis with a nanosecond column",
          "[series_aggregates]") {
  INFO("a regular nanosecond column matches the seconds axis");
  const std::vector<double> timestamps = {0.0, 1.0 / 30, 2.0 / 30, 3.0 / 30};
  auto nanoseconds = RegularTimestamps(1700000000000000000LL, 4);
  auto metrics = ComputeTimestampAxis(timestamps, nanoseconds, 0.5);
  REQUIRE((metrics.non_monotonic == 0));
  REQUIRE((metrics.ns_regressions == 0));
  REQUIRE((metrics.over_tolerance == 0));
  REQUIRE((metrics.max_deviation_ms < 1e-3));

  INFO("a repeated nanosecond sample counts as one regression");
  nanoseconds[2] = nanoseconds[1];
  metrics = ComputeTimestampAxis(timestamps, nanoseconds, 0.5);
  REQUIRE((metrics.ns_regressions == 1));

  INFO("a repeated seconds sample counts as one non-monotonic row");
  const std::vector<double> flat = {0.0, 1.0 / 30, 1.0 / 30, 3.0 / 30};
  metrics = ComputeTimestampAxis(flat, RegularTimestamps(0, 4), 0.5);
  REQUIRE((metrics.non_monotonic == 1));
  REQUIRE((metrics.first_non_monotonic == 1));
}

TEST_CASE("stereo sync reports the absolute frame delta percentiles", "[series_aggregates]") {
  INFO("one dropped right frame shows one two-frame delta");
  const std::vector<int64_t> left = {1000000, 2000000, 3000000, 4000000};
  const std::vector<int64_t> right = {1000000, 2000000, 4000000, 4000000};
  auto metrics = ComputeStereoSync(left, right);
  REQUIRE((metrics.rows == 4));
  REQUIRE((metrics.max_ms == Approx(1.0)));
  REQUIRE((metrics.worst_frame_index == 2));
  REQUIRE((metrics.p50_ms == Approx(0.0)));
  REQUIRE((metrics.p95_ms == Approx(0.85)));

  INFO("the worst frame follows the largest absolute delta");
  const std::vector<int64_t> other_right = {1000000, 2000200, 3000000, 4000500};
  metrics = ComputeStereoSync(left, other_right);
  REQUIRE((metrics.worst_frame_index == 3));
}

TEST_CASE("frame index continuity points at the first bad row", "[series_aggregates]") {
  INFO("contiguous frame indices report no mismatch");
  const std::vector<int64_t> contiguous = {0, 1, 2, 3};
  auto metrics = ComputeFrameIndex(contiguous, contiguous, true);
  REQUIRE((metrics.frame_index_mismatches == 0));
  REQUIRE((metrics.source_frame_index_mismatches == 0));
  REQUIRE((metrics.first_bad_frame == -1));

  INFO("a skipped and a repeated source index are reported separately");
  const std::vector<int64_t> broken = {0, 1, 5, 3};
  const std::vector<int64_t> broken_source = {0, 2, 2, 3};
  metrics = ComputeFrameIndex(broken, broken_source, true);
  REQUIRE((metrics.frame_index_mismatches == 1));
  REQUIRE((metrics.first_bad_frame == 2));
  REQUIRE((metrics.source_frame_index_mismatches == 1));
  REQUIRE((metrics.first_bad_source_frame == 1));
}

TEST_CASE("imu rate measures monotonic runs against a nominal rate", "[series_aggregates]") {
  INFO("a full second of 600 Hz samples is one usable range");
  const auto timestamps = RegularTimestamps(0, kOneSecondNs / 600, 601);
  auto metrics = ComputeImuRate(timestamps, 600.0);
  REQUIRE((metrics.samples == 601));
  REQUIRE((metrics.usable_ranges == 1));
  REQUIRE((metrics.measured_hz == Approx(600.0).epsilon(1e-6)));
  REQUIRE((metrics.missing_ratio == Approx(0.0).margin(1e-9)));

  INFO("two samples measured against a 600 Hz nominal rate miss most of the window");
  metrics = ComputeImuRate({0, kOneSecondNs}, 600.0);
  REQUIRE((metrics.measured_hz == Approx(1.0)));
  REQUIRE((metrics.missing_ratio == Approx(599.0 / 600.0)));

  INFO("a repeated sample splits the run in two and keeps both usable");
  const std::vector<int64_t> broken = {0, 1000000, 1000000, 2000000};
  metrics = ComputeImuRate(broken, 1000.0);
  REQUIRE((metrics.ranges == 2));
  REQUIRE((metrics.usable_ranges == 2));
  REQUIRE((metrics.measured_hz == Approx(1000.0)));
  REQUIRE((metrics.missing_ratio == Approx(0.0).margin(1e-9)));
}

TEST_CASE("imu rate rejects a non-positive or non-finite nominal rate", "[series_aggregates]") {
  INFO("zero, negative, NaN and both infinities are rejected");
  const std::vector<int64_t> timestamps = {0, 1000000, 2000000};
  REQUIRE_THROWS_AS(ComputeImuRate(timestamps, 0.0), InvalidInputException);
  REQUIRE_THROWS_AS(ComputeImuRate(timestamps, -1.0), InvalidInputException);
  REQUIRE_THROWS_AS(ComputeImuRate(timestamps, kQualityNan), InvalidInputException);
  REQUIRE_THROWS_AS(ComputeImuRate(timestamps, std::numeric_limits<double>::infinity()),
                    InvalidInputException);
  REQUIRE_THROWS_AS(ComputeImuRate(timestamps, -std::numeric_limits<double>::infinity()),
                    InvalidInputException);
}

TEST_CASE("imu duplicates compare whole adjacent samples", "[series_aggregates]") {
  INFO("three groups of six with the last group differing in one sample");
  const std::vector<double> samples = {1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 7};
  auto metrics = ComputeAdjacentDuplicates(samples, 6);
  REQUIRE((metrics.rows == 3));
  REQUIRE((metrics.adjacent_pairs == 2));
  REQUIRE((metrics.duplicates == 1));

  INFO("NaN samples still form a duplicate group");
  const std::vector<double> with_nan = {kQualityNan, kQualityNan, kQualityNan, kQualityNan};
  metrics = ComputeAdjacentDuplicates(with_nan, 2);
  REQUIRE((metrics.duplicates == 1));
}

TEST_CASE("quantile selects from unordered input without a full sort", "[series_aggregates]") {
  INFO("the interpolated edges match the sorted-input values");
  const std::vector<double> values = {4.0, 1.0, 3.0, 2.0};
  REQUIRE((Quantile(values, 0.5) == Approx(2.5)));
  REQUIRE((Quantile(values, 0.0) == Approx(1.0)));
  REQUIRE((Quantile(values, 1.0) == Approx(4.0)));
  REQUIRE((Quantile(values, 0.95) == Approx(3.85)));

  INFO("the selection path above the sort threshold agrees with a sorted copy");
  std::vector<double> large;
  large.reserve(5000);
  for (size_t index = 0; index < 5000; index++) {
    large.push_back(static_cast<double>((index * 2654435761ULL) % 1000003));
  }
  std::vector<double> sorted(large);
  std::sort(sorted.begin(), sorted.end());
  for (const double q : {0.0, 0.25, 0.5, 0.95, 0.99, 1.0}) {
    REQUIRE((Quantile(large, q) == Quantile(sorted, q)));
  }

  INFO("a single element and an empty input keep their sentinel values");
  REQUIRE((Quantile({7.5}, 0.5) == 7.5));
  REQUIRE((Quantile({7.5}, 0.0) == 7.5));
  REQUIRE(std::isnan(Quantile({}, 0.5)));
}

TEST_CASE("quantiles shares one selection across the requested probabilities",
          "[series_aggregates]") {
  INFO("p50 and p95 come from the same unordered input as their single calls");
  std::vector<double> values;
  values.reserve(3000);
  for (size_t index = 0; index < 3000; index++) {
    values.push_back(static_cast<double>((index * 40503ULL) % 7919));
  }
  const auto both = Quantiles(values, {0.50, 0.95});
  REQUIRE((both.size() == 2));
  REQUIRE((both[0] == Quantile(values, 0.50)));
  REQUIRE((both[1] == Quantile(values, 0.95)));

  INFO("an empty input yields one NaN per probability");
  const auto missing = Quantiles({}, {0.0, 0.5, 1.0});
  REQUIRE((missing.size() == 3));
  for (const double value : missing) {
    REQUIRE(std::isnan(value));
  }
}

TEST_CASE("quantile orders NaN and Infinity the way the comparison does", "[series_aggregates]") {
  INFO("a NaN has no fixed position, so only the reachable ends are pinned");
  std::vector<double> values;
  for (size_t index = 0; index < 4000; index++) {
    values.push_back(static_cast<double>(index));
  }
  values.push_back(kQualityNan);
  REQUIRE((Quantile(values, 0.0) == 0.0));
  REQUIRE(!std::isnan(Quantile(values, 0.5)));
  REQUIRE((Quantile(values, 0.5) >= 0.0));
  REQUIRE((Quantile(values, 0.5) <= 3999.0));

  INFO("infinities sort to the ends and are selected in place");
  std::vector<double> extremes;
  for (size_t index = 0; index < 4000; index++) {
    extremes.push_back(static_cast<double>(index));
  }
  extremes.push_back(std::numeric_limits<double>::infinity());
  extremes.push_back(-std::numeric_limits<double>::infinity());
  REQUIRE((Quantile(extremes, 0.0) == -std::numeric_limits<double>::infinity()));
  REQUIRE((Quantile(extremes, 1.0) == std::numeric_limits<double>::infinity()));
  std::vector<double> sorted_extremes(extremes);
  std::sort(sorted_extremes.begin(), sorted_extremes.end());
  for (const double q : {0.0, 0.5, 0.99, 1.0}) {
    REQUIRE((Quantile(extremes, q) == Quantile(sorted_extremes, q)));
  }
}

TEST_CASE("stereo sync takes p50 and p95 from one selection", "[series_aggregates]") {
  INFO("a 200 frame ladder keeps both percentiles on their sorted positions");
  std::vector<int64_t> left;
  std::vector<int64_t> right;
  for (int64_t index = 0; index < 200; index++) {
    left.push_back(1700000000000000000LL + index * 1000000LL);
    right.push_back(1700000000000000000LL + index * 1000000LL + (index * 37 % 5000) * 1000LL);
  }
  const auto metrics = ComputeStereoSync(left, right);
  REQUIRE((metrics.rows == 200));
  REQUIRE((metrics.p50_ms == ExactDouble(1.8475)));
  REQUIRE((metrics.p95_ms == ExactDouble(4.62685)));
  REQUIRE((metrics.max_ms == ExactDouble(4.995)));
}

TEST_CASE("imu rate reports min and max rate from one selection", "[series_aggregates]") {
  INFO("four identical segments give one distinct rate");
  std::vector<int64_t> timestamps;
  for (int64_t segment = 0; segment < 4; segment++) {
    const int64_t base = 1700000000000000000LL + segment * 2 * kOneSecondNs;
    for (int64_t index = 0; index < 50; index++) {
      timestamps.push_back(base + index * 10000000LL);
    }
  }
  const auto metrics = ComputeImuRate(timestamps, 100.0);
  REQUIRE((metrics.ranges == 4));
  REQUIRE((metrics.usable_ranges == 4));
  REQUIRE((metrics.measured_hz == ExactDouble(100.0)));
  REQUIRE((metrics.range_hz_min == ExactDouble(100.0)));
  REQUIRE((metrics.range_hz_max == ExactDouble(100.0)));
}

TEST_CASE("imu rate keeps the int64 range as the longest span a range carries",
          "[series_aggregates]") {
  INFO("a range of exactly the int64 maximum span reports its rate instead of NaN");
  auto metrics = ComputeImuRate({0, kInt64Max}, 1.0);
  REQUIRE((metrics.samples == 2));
  REQUIRE((metrics.ranges == 1));
  REQUIRE((metrics.usable_ranges == 1));
  REQUIRE((metrics.measured_hz == ExactDouble(1e9 / static_cast<double>(kInt64Max))));
  REQUIRE((metrics.range_hz_min == ExactDouble(1e9 / static_cast<double>(kInt64Max))));
  REQUIRE((metrics.range_hz_max == ExactDouble(1e9 / static_cast<double>(kInt64Max))));

  INFO("a monotonic range wider than the int64 maximum span is refused, not wrapped to NaN");
  REQUIRE_THROWS_AS(
      ComputeImuRate({-static_cast<int64_t>(uint64_t{1} << 62U), 0, kInt64Max}, 1000.0),
      InvalidInputException);

  INFO("the two int64 ends still split into single-sample ranges at the gap threshold");
  const auto split = ComputeImuRate({kInt64Min, kInt64Max}, 1000.0);
  REQUIRE((split.samples == 2));
  REQUIRE((split.ranges == 2));
  REQUIRE((split.usable_ranges == 0));
}

TEST_CASE("adjacent duplicates compare whole samples in one pass", "[series_aggregates]") {
  INFO("rows built in pairs repeat exactly once per pair, however wide the row is");
  std::vector<double> samples;
  constexpr size_t kWidth = 64;
  constexpr size_t kRows = 400;
  for (size_t row = 0; row < kRows; row++) {
    const size_t pair = row / 2;
    for (size_t column = 0; column < kWidth; column++) {
      const auto group = static_cast<double>(pair);
      samples.push_back(group * 10.0 + static_cast<double>(column));
    }
  }
  const auto metrics = ComputeAdjacentDuplicates(samples, kWidth);
  REQUIRE((metrics.rows == static_cast<int64_t>(kRows)));
  REQUIRE((metrics.adjacent_pairs == static_cast<int64_t>(kRows) - 1));
  REQUIRE((metrics.duplicates == static_cast<int64_t>(kRows) / 2));

  INFO("a sample count that is not a whole number of rows is rejected");
  REQUIRE_THROWS_AS(ComputeAdjacentDuplicates(std::vector<double>(7, 1.0), 2),
                    InvalidInputException);

  INFO("a zero width reports an empty result instead of dividing by zero");
  const auto empty = ComputeAdjacentDuplicates(std::vector<double>(4, 1.0), 0);
  REQUIRE((empty.rows == 0));
  REQUIRE((empty.duplicates == 0));
}

TEST_CASE("adjacent duplicate width mismatches name both widths", "[series_aggregates]") {
  INFO("the message reports the width every sample has and the width this one has");
  try {
    ThrowAdjacentDuplicateWidthMismatch(2, 3);
    FAIL("a width mismatch has to throw");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what())
                 .find("adjacent_duplicate_stats needs one width per input: "
                       "first sample had 2 values, this one has 3") != std::string::npos));
  }

  INFO("a sample count that is not a whole number of rows reports the same message");
  try {
    ComputeAdjacentDuplicates(std::vector<double>(7, 1.0), 2);
    FAIL("a sample count that is not a whole number of rows has to throw");
  } catch (const InvalidInputException& error) {
    REQUIRE((std::string(error.what()).find("first sample had 2 values, this one has 7") !=
             std::string::npos));
  }
}

TEST_CASE("coverage finds the monotonic run with the smallest edge gaps", "[series_aggregates]") {
  INFO("a run pinned to the window reports no edge gap");
  const auto timestamps = RegularTimestamps(kOneSecondNs, kOneSecondNs, 5);
  auto metrics = ComputeCoverage(timestamps, kOneSecondNs, 5 * kOneSecondNs);
  REQUIRE((metrics.samples == 5));
  REQUIRE((metrics.ranges == 1));
  REQUIRE((metrics.head_gap_ms == Approx(0.0)));
  REQUIRE((metrics.tail_gap_ms == Approx(0.0)));

  INFO("a window opening one second earlier reports a one second head gap");
  metrics = ComputeCoverage(timestamps, 0, 5 * kOneSecondNs);
  REQUIRE((metrics.head_gap_ms == Approx(1000.0)));
  REQUIRE((metrics.tail_gap_ms == Approx(0.0)));

  INFO("two out-of-order runs pick the one with the smaller head gap");
  const std::vector<int64_t> split = {4000000000, 5000000000, kOneSecondNs, 2000000000};
  metrics = ComputeCoverage(split, kOneSecondNs, 5000000000);
  REQUIRE((metrics.ranges == 2));
  REQUIRE((metrics.head_gap_ms == Approx(3000.0)));
  REQUIRE((metrics.tail_gap_ms == Approx(0.0)));
}

TEST_CASE("stamp spread measures the frame's roles only when two are present",
          "[series_aggregates]") {
  INFO("a missing pose leaves only the two roles that are present in every frame");
  const std::vector<int64_t> video = {1000000000, 2000000000, 3000000000};
  const std::vector<int64_t> depth = {1001000000, 2001000000, kMissingTimestamp};
  const std::vector<int64_t> pose = {kMissingTimestamp, kMissingTimestamp, kMissingTimestamp};
  auto metrics = ComputeStampSpread(video, depth, pose, 5.0);
  REQUIRE((metrics.rows == 2));
  REQUIRE((metrics.exceeded == 0));
  REQUIRE((metrics.max_spread_ms == Approx(1.0)));

  INFO("a twenty millisecond depth offset exceeds a ten millisecond tolerance");
  const std::vector<int64_t> late_depth = {1020000000, 2001000000, 3000000000};
  metrics = ComputeStampSpread(video, late_depth, pose, 10.0);
  REQUIRE((metrics.rows == 3));
  REQUIRE((metrics.exceeded == 1));
  REQUIRE((metrics.max_spread_ms == Approx(20.0)));
}

TEST_CASE("timestamp axis measures offsets across the whole int64 range", "[series_aggregates]") {
  INFO("the two int64 extremes are one full span apart");
  const std::vector<double> timestamps = {0.0, 0.0};
  const std::vector<int64_t> nanoseconds = {kInt64Min, kInt64Max};
  auto metrics = ComputeTimestampAxis(timestamps, nanoseconds, 0.5);
  REQUIRE((metrics.rows == 2));
  REQUIRE((metrics.ns_regressions == 0));
  REQUIRE((metrics.non_monotonic == 1));
  REQUIRE((metrics.over_tolerance == 1));
  REQUIRE((metrics.max_deviation_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
}

TEST_CASE("stereo sync keeps deltas wider than int64", "[series_aggregates]") {
  INFO("every percentile reports the full span once the delta leaves int64");
  const std::vector<int64_t> left = {kInt64Min};
  const std::vector<int64_t> right = {kInt64Max};
  const auto metrics = ComputeStereoSync(left, right);
  REQUIRE((metrics.rows == 1));
  REQUIRE((metrics.worst_frame_index == 0));
  REQUIRE((metrics.max_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
  REQUIRE((metrics.p50_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
  REQUIRE((metrics.p95_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
}

TEST_CASE("coverage measures window gaps across the whole int64 range", "[series_aggregates]") {
  INFO("a window spanning the int64 extremes reports the full span as head gap");
  const std::vector<int64_t> timestamps = {kInt64Max, kInt64Min};
  const auto metrics = ComputeCoverage(timestamps, kInt64Min, kInt64Max);
  REQUIRE((metrics.samples == 2));
  REQUIRE((metrics.ranges == 2));
  REQUIRE((metrics.head_gap_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
  REQUIRE((metrics.tail_gap_ms == Approx(0.0)));
}

TEST_CASE("stamp spread measures the full int64 range between roles", "[series_aggregates]") {
  INFO("video and depth at opposite int64 ends exceed any tolerance by the full span");
  const std::vector<int64_t> video = {kInt64Max};
  const std::vector<int64_t> depth = {kInt64Min + 1};
  const std::vector<int64_t> pose = {kMissingTimestamp};
  const auto metrics = ComputeStampSpread(video, depth, pose, 1.0);
  REQUIRE((metrics.rows == 1));
  REQUIRE((metrics.exceeded == 1));
  REQUIRE((metrics.max_spread_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
  REQUIRE((metrics.p95_spread_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
}

TEST_CASE("stamp spread counts the int64 minimum as a timestamp when its role is present",
          "[series_aggregates]") {
  INFO("the lowest int64 value is a legal timestamp, not an absent role");
  std::vector<StampSpreadRow> rows(1);
  rows[0].values[0] = kInt64Min;
  rows[0].present[0] = true;
  rows[0].values[1] = kInt64Min;
  rows[0].present[1] = true;
  auto metrics = ComputeStampSpread(rows, 1.0);
  REQUIRE((metrics.rows == 1));
  REQUIRE((metrics.exceeded == 0));
  REQUIRE((metrics.max_spread_ms == Approx(0.0)));
  REQUIRE((metrics.p95_spread_ms == Approx(0.0)));

  INFO("an absent pose does not hide the two present roles at the int64 ends");
  rows[0].values[0] = kInt64Max;
  rows[0].values[1] = kInt64Min;
  rows[0].present[2] = false;
  metrics = ComputeStampSpread(rows, 1.0);
  REQUIRE((metrics.rows == 1));
  REQUIRE((metrics.exceeded == 1));
  REQUIRE((metrics.max_spread_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
  REQUIRE((metrics.p95_spread_ms == ExactDouble(::hyleon::testing::kInt64SpanMs)));
}

TEST_CASE("aggregate append keeps arena growth aligned for wide elements", "[series_aggregates]") {
  INFO("one hundred appends grow the arena to one hundred and twenty eight slots");
  ArenaAllocator allocator(Allocator::DefaultAllocator());
  allocator.Allocate(1);
  struct Probe {
    int64_t stamp = 0;
    double value = 0;
  };
  Probe* items = nullptr;
  idx_t count = 0;
  idx_t capacity = 0;
  for (int64_t index = 0; index < 100; index++) {
    Probe probe;
    probe.stamp = index;
    probe.value = static_cast<double>(index);
    AggregateAppendElement(items, count, capacity, probe, allocator);
    REQUIRE((CastPointerToValue(items) % alignof(Probe) == 0));
  }
  REQUIRE((count == 100));
  REQUIRE((capacity == 128));
  std::span<Probe const> const appended(items, count);
  for (int64_t index = 0; index < 100; index++) {
    REQUIRE((appended[index].stamp == index));
    REQUIRE((appended[index].value == Approx(static_cast<double>(index))));
  }
}

}
}
