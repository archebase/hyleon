#include "duckdb/hyleon/functions/quality/series_aggregates.hpp"

#include "duckdb/hyleon/functions/quality/aggregate_state_support.hpp"
#include "duckdb/hyleon/functions/quality/series_metrics.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::quality {
namespace {

template <class STATE>
double ParameterOf(STATE& state) {
  return state.parameter_set ? state.parameter : static_cast<double>(0);
}

constexpr std::array<AggregateField, 5> kFrameRateFields = {{
    {"rows", LogicalTypeId::BIGINT},
    {"dt_median_s", LogicalTypeId::DOUBLE},
    {"fps_median", LogicalTypeId::DOUBLE},
    {"fps_effective", LogicalTypeId::DOUBLE},
    {"dt_outlier_ratio", LogicalTypeId::DOUBLE},
}};

constexpr std::array<AggregateField, 9> kTimestampAxisFields = {{
    {"rows", LogicalTypeId::BIGINT},
    {"non_monotonic", LogicalTypeId::BIGINT},
    {"first_non_monotonic", LogicalTypeId::BIGINT},
    {"ns_regressions", LogicalTypeId::BIGINT},
    {"over_tolerance", LogicalTypeId::BIGINT},
    {"fps", LogicalTypeId::DOUBLE},
    {"tolerance_ms", LogicalTypeId::DOUBLE},
    {"max_deviation_ms", LogicalTypeId::DOUBLE},
    {"p99_deviation_ms", LogicalTypeId::DOUBLE},
}};

constexpr std::array<AggregateField, 5> kStereoSyncFields = {{
    {"rows", LogicalTypeId::BIGINT},
    {"p50_ms", LogicalTypeId::DOUBLE},
    {"p95_ms", LogicalTypeId::DOUBLE},
    {"max_ms", LogicalTypeId::DOUBLE},
    {"worst_frame_index", LogicalTypeId::BIGINT},
}};

constexpr std::array<AggregateField, 6> kFrameIndexFields = {{
    {"rows", LogicalTypeId::BIGINT},
    {"frame_index_mismatches", LogicalTypeId::BIGINT},
    {"source_frame_index_mismatches", LogicalTypeId::BIGINT},
    {"first_bad_frame", LogicalTypeId::BIGINT},
    {"first_bad_source_frame", LogicalTypeId::BIGINT},
    {"has_source", LogicalTypeId::BOOLEAN},
}};

constexpr std::array<AggregateField, 7> kImuRateFields = {{
    {"samples", LogicalTypeId::BIGINT},
    {"ranges", LogicalTypeId::BIGINT},
    {"usable_ranges", LogicalTypeId::BIGINT},
    {"measured_hz", LogicalTypeId::DOUBLE},
    {"range_hz_min", LogicalTypeId::DOUBLE},
    {"range_hz_max", LogicalTypeId::DOUBLE},
    {"missing_ratio", LogicalTypeId::DOUBLE},
}};

constexpr std::array<AggregateField, 3> kImuDuplicatesFields = {{
    {"rows", LogicalTypeId::BIGINT},
    {"adjacent_pairs", LogicalTypeId::BIGINT},
    {"duplicates", LogicalTypeId::BIGINT},
}};

constexpr std::array<AggregateField, 4> kCoverageFields = {{
    {"samples", LogicalTypeId::BIGINT},
    {"ranges", LogicalTypeId::BIGINT},
    {"head_gap_ms", LogicalTypeId::DOUBLE},
    {"tail_gap_ms", LogicalTypeId::DOUBLE},
}};

constexpr std::array<AggregateField, 4> kStampSpreadFields = {{
    {"rows", LogicalTypeId::BIGINT},
    {"exceeded", LogicalTypeId::BIGINT},
    {"max_spread_ms", LogicalTypeId::DOUBLE},
    {"p95_spread_ms", LogicalTypeId::DOUBLE},
}};

struct FrameRateState {
  idx_t count = 0;
  idx_t capacity = 0;
  double* timestamps = nullptr;
  double parameter = 0;
  bool parameter_set = false;
};

void FrameRateUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                     Vector& state_vector, idx_t count) {
  std::span<FrameRateState* const> const states =
      AggregateStates<FrameRateState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 2);
  duckdb::hyleon::types::DoubleColumnReader const timestamps(input_vectors[0]);
  duckdb::hyleon::types::DoubleColumnReader const parameter(input_vectors[1]);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    CaptureParameter(state, parameter, row);
    if (timestamps.IsNull(row)) {
      continue;
    }
    AppendAggregateValue(state, &FrameRateState::timestamps, timestamps.Get(row), input);
  }
}

void FrameRateCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &FrameRateState::timestamps, AdoptParameter{});
}

void FrameRateFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                       Vector& result, idx_t count, idx_t offset) {
  std::span<FrameRateState* const> const states =
      AggregateStates<FrameRateState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (state.count == 0 || !state.parameter_set) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::span<const double> const timestamp_range(state.timestamps, state.count);
    const std::vector<double> timestamps(timestamp_range.begin(), timestamp_range.end());
    const auto metrics = ComputeFrameRate(timestamps, ParameterOf(state));
    result.SetValue(row + offset,
                    AggregateStructValue(
                        kFrameRateFields,
                        {Value::BIGINT(metrics.rows), Value::DOUBLE(metrics.dt_median_s),
                         Value::DOUBLE(metrics.fps_median), Value::DOUBLE(metrics.fps_effective),
                         Value::DOUBLE(metrics.dt_outlier_ratio)}));
  }
}

struct TimestampAxisItem {
  double timestamp = 0;
  int64_t timestamp_ns = 0;
};

struct TimestampAxisState {
  idx_t count = 0;
  idx_t capacity = 0;
  TimestampAxisItem* items = nullptr;
  double parameter = 0;
  bool parameter_set = false;
};

void TimestampAxisUpdate(Vector* inputs, AggregateInputData& input,
                         [[maybe_unused]] idx_t input_count, Vector& state_vector, idx_t count) {
  std::span<TimestampAxisState* const> const states =
      AggregateStates<TimestampAxisState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 3);
  duckdb::hyleon::types::DoubleColumnReader const timestamps(input_vectors[0]);
  duckdb::hyleon::types::BigIntColumnReader const nanoseconds(input_vectors[1]);
  duckdb::hyleon::types::DoubleColumnReader const parameter(input_vectors[2]);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    CaptureParameter(state, parameter, row);
    if (timestamps.IsNull(row) || nanoseconds.IsNull(row)) {
      continue;
    }
    TimestampAxisItem item;
    item.timestamp = timestamps.Get(row);
    item.timestamp_ns = nanoseconds.Get(row);
    AppendAggregateValue(state, &TimestampAxisState::items, item, input);
  }
}

void TimestampAxisCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &TimestampAxisState::items, AdoptParameter{});
}

void TimestampAxisFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                           Vector& result, idx_t count, idx_t offset) {
  std::span<TimestampAxisState* const> const states =
      AggregateStates<TimestampAxisState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    std::span<TimestampAxisItem const> const items(state.items, state.count);
    if (state.count == 0 || !state.parameter_set) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::vector<double> timestamps(state.count);
    std::vector<int64_t> nanoseconds(state.count);
    for (idx_t index = 0; index < state.count; index++) {
      timestamps[index] = items[index].timestamp;
      nanoseconds[index] = items[index].timestamp_ns;
    }
    const auto metrics = ComputeTimestampAxis(timestamps, nanoseconds, ParameterOf(state));
    result.SetValue(
        row + offset,
        AggregateStructValue(
            kTimestampAxisFields,
            {Value::BIGINT(metrics.rows), Value::BIGINT(metrics.non_monotonic),
             Value::BIGINT(metrics.first_non_monotonic), Value::BIGINT(metrics.ns_regressions),
             Value::BIGINT(metrics.over_tolerance), Value::DOUBLE(metrics.fps),
             Value::DOUBLE(metrics.tolerance_ms), Value::DOUBLE(metrics.max_deviation_ms),
             Value::DOUBLE(metrics.p99_deviation_ms)}));
  }
}

struct StereoSyncItem {
  int64_t left = 0;
  int64_t right = 0;
};

struct StereoSyncState {
  idx_t count = 0;
  idx_t capacity = 0;
  StereoSyncItem* items = nullptr;
};

void StereoSyncUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                      Vector& state_vector, idx_t count) {
  std::span<StereoSyncState* const> const states =
      AggregateStates<StereoSyncState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 2);
  duckdb::hyleon::types::BigIntColumnReader const left(input_vectors[0]);
  duckdb::hyleon::types::BigIntColumnReader const right(input_vectors[1]);
  for (idx_t row = 0; row < count; row++) {
    if (left.IsNull(row) || right.IsNull(row)) {
      continue;
    }
    StereoSyncItem item;
    item.left = left.Get(row);
    item.right = right.Get(row);
    AppendAggregateValue(*states[row], &StereoSyncState::items, item, input);
  }
}

void StereoSyncCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &StereoSyncState::items);
}

void StereoSyncFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                        Vector& result, idx_t count, idx_t offset) {
  std::span<StereoSyncState* const> const states =
      AggregateStates<StereoSyncState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    std::span<StereoSyncItem const> const items(state.items, state.count);
    if (state.count == 0) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::vector<int64_t> left(state.count);
    std::vector<int64_t> right(state.count);
    for (idx_t index = 0; index < state.count; index++) {
      left[index] = items[index].left;
      right[index] = items[index].right;
    }
    const auto metrics = ComputeStereoSync(left, right);
    result.SetValue(row + offset, AggregateStructValue(
                                      kStereoSyncFields,
                                      {Value::BIGINT(metrics.rows), Value::DOUBLE(metrics.p50_ms),
                                       Value::DOUBLE(metrics.p95_ms), Value::DOUBLE(metrics.max_ms),
                                       Value::BIGINT(metrics.worst_frame_index)}));
  }
}

struct FrameIndexItem {
  int64_t frame_index = 0;
  int64_t source_frame_index = 0;
  bool source_present = false;
};

struct FrameIndexState {
  idx_t count = 0;
  idx_t capacity = 0;
  FrameIndexItem* items = nullptr;
};

void FrameIndexUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                      Vector& state_vector, idx_t count) {
  std::span<FrameIndexState* const> const states =
      AggregateStates<FrameIndexState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 2);
  duckdb::hyleon::types::BigIntColumnReader const frame_index(input_vectors[0]);
  duckdb::hyleon::types::BigIntColumnReader const source_frame_index(input_vectors[1]);
  for (idx_t row = 0; row < count; row++) {
    if (frame_index.IsNull(row)) {
      continue;
    }
    FrameIndexItem item;
    item.frame_index = frame_index.Get(row);
    if (!source_frame_index.IsNull(row)) {
      item.source_frame_index = source_frame_index.Get(row);
      item.source_present = true;
    }
    AppendAggregateValue(*states[row], &FrameIndexState::items, item, input);
  }
}

void FrameIndexCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &FrameIndexState::items);
}

void FrameIndexFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                        Vector& result, idx_t count, idx_t offset) {
  std::span<FrameIndexState* const> const states =
      AggregateStates<FrameIndexState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    std::span<FrameIndexItem const> const items(state.items, state.count);
    if (state.count == 0) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::vector<int64_t> frame_index(state.count);
    std::vector<int64_t> source_frame_index(state.count);
    bool has_source = false;
    for (idx_t index = 0; index < state.count; index++) {
      frame_index[index] = items[index].frame_index;
      source_frame_index[index] = items[index].source_frame_index;
      has_source = has_source || items[index].source_present;
    }
    const auto metrics = ComputeFrameIndex(frame_index, source_frame_index, has_source);
    result.SetValue(
        row + offset,
        AggregateStructValue(
            kFrameIndexFields,
            {Value::BIGINT(metrics.rows), Value::BIGINT(metrics.frame_index_mismatches),
             Value::BIGINT(metrics.source_frame_index_mismatches),
             Value::BIGINT(metrics.first_bad_frame), Value::BIGINT(metrics.first_bad_source_frame),
             Value::BOOLEAN(metrics.has_source)}));
  }
}

struct ImuRateState {
  idx_t count = 0;
  idx_t capacity = 0;
  int64_t* timestamps = nullptr;
  double parameter = 0;
  bool parameter_set = false;
};

void ImuRateUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                   Vector& state_vector, idx_t count) {
  std::span<ImuRateState* const> const states = AggregateStates<ImuRateState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 2);
  duckdb::hyleon::types::BigIntColumnReader const timestamps(input_vectors[0]);
  duckdb::hyleon::types::DoubleColumnReader const parameter(input_vectors[1]);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    CaptureParameter(state, parameter, row);
    if (timestamps.IsNull(row)) {
      continue;
    }
    AppendAggregateValue(state, &ImuRateState::timestamps, timestamps.Get(row), input);
  }
}

void ImuRateCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &ImuRateState::timestamps, AdoptParameter{});
}

void ImuRateFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                     Vector& result, idx_t count, idx_t offset) {
  std::span<ImuRateState* const> const states = AggregateStates<ImuRateState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (state.count == 0 || !state.parameter_set) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::span<const int64_t> const timestamp_range(state.timestamps, state.count);
    const std::vector<int64_t> timestamps(timestamp_range.begin(), timestamp_range.end());
    const auto metrics = ComputeImuRate(timestamps, ParameterOf(state));
    result.SetValue(row + offset,
                    AggregateStructValue(
                        kImuRateFields,
                        {Value::BIGINT(metrics.samples), Value::BIGINT(metrics.ranges),
                         Value::BIGINT(metrics.usable_ranges), Value::DOUBLE(metrics.measured_hz),
                         Value::DOUBLE(metrics.range_hz_min), Value::DOUBLE(metrics.range_hz_max),
                         Value::DOUBLE(metrics.missing_ratio)}));
  }
}

struct ImuDuplicatesState {
  idx_t count = 0;
  idx_t capacity = 0;
  double* samples = nullptr;
  idx_t width = 0;
};

void ImuDuplicatesUpdate(Vector* inputs, AggregateInputData& input,
                         [[maybe_unused]] idx_t input_count, Vector& state_vector, idx_t count) {
  std::span<ImuDuplicatesState* const> const states =
      AggregateStates<ImuDuplicatesState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 1);
  duckdb::hyleon::types::DoubleListColumnReader samples(input_vectors[0], "sample", kQualityNan);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (samples.IsNull(row)) {
      continue;
    }
    const auto values = samples.Get(row);
    if (state.width == 0 && !values.empty()) {
      state.width = values.size();
    }
    if (values.size() != state.width) {
      ThrowAdjacentDuplicateWidthMismatch(state.width, values.size());
    }
    for (const double value : values) {
      AppendAggregateValue(state, &ImuDuplicatesState::samples, value, input);
    }
  }
}

void ImuDuplicatesCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &ImuDuplicatesState::samples,
               [](const ImuDuplicatesState& from, ImuDuplicatesState& to) {
                 if (to.width == 0) {
                   to.width = from.width;
                   return;
                 }
                 if (from.width != 0 && from.width != to.width) {
                   ThrowAdjacentDuplicateWidthMismatch(to.width, from.width);
                 }
               });
}

void ImuDuplicatesFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                           Vector& result, idx_t count, idx_t offset) {
  std::span<ImuDuplicatesState* const> const states =
      AggregateStates<ImuDuplicatesState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (state.width == 0) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::span<const double> const sample_range(state.samples, state.count);
    const std::vector<double> samples(sample_range.begin(), sample_range.end());
    const auto metrics = ComputeAdjacentDuplicates(samples, state.width);
    result.SetValue(row + offset, AggregateStructValue(kImuDuplicatesFields,
                                                       {Value::BIGINT(metrics.rows),
                                                        Value::BIGINT(metrics.adjacent_pairs),
                                                        Value::BIGINT(metrics.duplicates)}));
  }
}

struct CoverageState {
  idx_t count = 0;
  idx_t capacity = 0;
  int64_t* timestamps = nullptr;
  int64_t window_start = 0;
  int64_t window_end = 0;
  bool window_set = false;
};

void CoverageUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                    Vector& state_vector, idx_t count) {
  std::span<CoverageState* const> const states =
      AggregateStates<CoverageState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 3);
  duckdb::hyleon::types::BigIntColumnReader const timestamps(input_vectors[0]);
  duckdb::hyleon::types::BigIntColumnReader const window_start(input_vectors[1]);
  duckdb::hyleon::types::BigIntColumnReader const window_end(input_vectors[2]);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    CaptureWindow(state, window_start, window_end, row);
    if (timestamps.IsNull(row)) {
      continue;
    }
    AppendAggregateValue(state, &CoverageState::timestamps, timestamps.Get(row), input);
  }
}

void CoverageCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &CoverageState::timestamps, AdoptWindow{});
}

void CoverageFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                      Vector& result, idx_t count, idx_t offset) {
  std::span<CoverageState* const> const states =
      AggregateStates<CoverageState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (state.count == 0 || !state.window_set) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::span<const int64_t> const timestamp_range(state.timestamps, state.count);
    const std::vector<int64_t> timestamps(timestamp_range.begin(), timestamp_range.end());
    const auto metrics = ComputeCoverage(timestamps, state.window_start, state.window_end);
    result.SetValue(row + offset,
                    AggregateStructValue(
                        kCoverageFields,
                        {Value::BIGINT(metrics.samples), Value::BIGINT(metrics.ranges),
                         Value::DOUBLE(metrics.head_gap_ms), Value::DOUBLE(metrics.tail_gap_ms)}));
  }
}

struct StampSpreadItem {
  std::array<int64_t, 3> values{};
  std::array<bool, 3> present{};
};

struct StampSpreadState {
  idx_t count = 0;
  idx_t capacity = 0;
  StampSpreadItem* items = nullptr;
  double parameter = 0;
  bool parameter_set = false;
};

void StampSpreadUpdate(Vector* inputs, AggregateInputData& input,
                       [[maybe_unused]] idx_t input_count, Vector& state_vector, idx_t count) {
  std::span<StampSpreadState* const> const states =
      AggregateStates<StampSpreadState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 4);
  duckdb::hyleon::types::BigIntColumnReader const video(input_vectors[0]);
  duckdb::hyleon::types::BigIntColumnReader const depth(input_vectors[1]);
  duckdb::hyleon::types::BigIntColumnReader const pose(input_vectors[2]);
  duckdb::hyleon::types::DoubleColumnReader const parameter(input_vectors[3]);
  const std::array<duckdb::hyleon::types::BigIntColumnReader const*, 3> roles = {&video, &depth,
                                                                                 &pose};
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    CaptureParameter(state, parameter, row);
    StampSpreadItem item;
    bool present = false;
    for (idx_t role = 0; role < 3; role++) {
      const auto& role_input = *roles.at(static_cast<size_t>(role));
      if (role_input.IsNull(row)) {
        continue;
      }
      std::span(item.values)[role] = role_input.Get(row);
      std::span(item.present)[role] = true;
      present = true;
    }
    if (!present) {
      continue;
    }
    AppendAggregateValue(*states[row], &StampSpreadState::items, item, input);
  }
}

void StampSpreadCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &StampSpreadState::items, AdoptParameter{});
}

void StampSpreadFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                         Vector& result, idx_t count, idx_t offset) {
  std::span<StampSpreadState* const> const states =
      AggregateStates<StampSpreadState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    std::span<StampSpreadItem const> const items(state.items, state.count);
    if (state.count == 0 || !state.parameter_set) {
      FlatVector::SetNull(result, row + offset, true);
      continue;
    }
    std::vector<StampSpreadRow> rows(state.count);
    for (idx_t index = 0; index < state.count; index++) {
      rows[index].values = items[index].values;
      rows[index].present = items[index].present;
    }
    const auto metrics = ComputeStampSpread(rows, ParameterOf(state));
    result.SetValue(row + offset, AggregateStructValue(
                                      kStampSpreadFields,
                                      {Value::BIGINT(metrics.rows), Value::BIGINT(metrics.exceeded),
                                       Value::DOUBLE(metrics.max_spread_ms),
                                       Value::DOUBLE(metrics.p95_spread_ms)}));
  }
}

}

void RegisterSeriesAggregates(ExtensionLoader& loader) {
  AggregateFunction const frame_rate(
      Identifier("frame_rate_stats"), {LogicalType::DOUBLE, LogicalType::DOUBLE},
      AggregateStructType(kFrameRateFields), AggregateStateSize<FrameRateState>,
      AggregateStateInit<FrameRateState>, FrameRateUpdate, FrameRateCombine, FrameRateFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(frame_rate);

  AggregateFunction const timestamp_axis(
      Identifier("timestamp_axis_stats"),
      {LogicalType::DOUBLE, LogicalType::BIGINT, LogicalType::DOUBLE},
      AggregateStructType(kTimestampAxisFields), AggregateStateSize<TimestampAxisState>,
      AggregateStateInit<TimestampAxisState>, TimestampAxisUpdate, TimestampAxisCombine,
      TimestampAxisFinalize, FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(timestamp_axis);

  AggregateFunction const stereo_sync(
      Identifier("stamp_pair_delta"), {LogicalType::BIGINT, LogicalType::BIGINT},
      AggregateStructType(kStereoSyncFields), AggregateStateSize<StereoSyncState>,
      AggregateStateInit<StereoSyncState>, StereoSyncUpdate, StereoSyncCombine, StereoSyncFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(stereo_sync);

  AggregateFunction const frame_index(
      Identifier("index_continuity"), {LogicalType::BIGINT, LogicalType::BIGINT},
      AggregateStructType(kFrameIndexFields), AggregateStateSize<FrameIndexState>,
      AggregateStateInit<FrameIndexState>, FrameIndexUpdate, FrameIndexCombine, FrameIndexFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(frame_index);

  AggregateFunction const imu_rate(
      Identifier("sample_rate_stats"), {LogicalType::BIGINT, LogicalType::DOUBLE},
      AggregateStructType(kImuRateFields), AggregateStateSize<ImuRateState>,
      AggregateStateInit<ImuRateState>, ImuRateUpdate, ImuRateCombine, ImuRateFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(imu_rate);

  AggregateFunction const imu_duplicates(
      Identifier("adjacent_duplicate_stats"), {LogicalType::LIST(LogicalType::DOUBLE)},
      AggregateStructType(kImuDuplicatesFields), AggregateStateSize<ImuDuplicatesState>,
      AggregateStateInit<ImuDuplicatesState>, ImuDuplicatesUpdate, ImuDuplicatesCombine,
      ImuDuplicatesFinalize, FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(imu_duplicates);

  AggregateFunction const coverage(
      Identifier("timestamp_coverage"),
      {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT},
      AggregateStructType(kCoverageFields), AggregateStateSize<CoverageState>,
      AggregateStateInit<CoverageState>, CoverageUpdate, CoverageCombine, CoverageFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(coverage);

  AggregateFunction const stamp_spread(
      Identifier("stamp_spread"),
      {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::DOUBLE},
      AggregateStructType(kStampSpreadFields), AggregateStateSize<StampSpreadState>,
      AggregateStateInit<StampSpreadState>, StampSpreadUpdate, StampSpreadCombine,
      StampSpreadFinalize, FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(stamp_spread);
}

}
