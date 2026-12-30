#include "duckdb/hyleon/functions/quality/quality_aggregate.hpp"

#include "duckdb/hyleon/functions/quality/aggregate_state_support.hpp"
#include "duckdb/hyleon/functions/quality/quality_metrics.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::quality {
namespace {

struct TrajectoryFrame {
  int64_t t_ns = 0;
  std::array<double, 3> position = {0, 0, 0};
  std::array<double, 4> orientation = {0, 0, 0, 1};
};

struct TrajectoryAggState {
  idx_t count = 0;
  idx_t capacity = 0;
  TrajectoryFrame* frames = nullptr;
};

struct HandFrame {
  int64_t t_ns = 0;
  bool valid = false;
  std::array<double, 63> keypoints = {0};
};

struct HandAggState {
  idx_t count = 0;
  idx_t capacity = 0;
  HandFrame* frames = nullptr;
};

void ReadDoubles(std::span<const double> const values, double* target, idx_t expected,
                 const char* what) {
  duckdb::hyleon::types::RequireDoubleCount(values.size(), expected, what);
  std::span<double> const targets(target, expected);
  for (idx_t index = 0; index < expected; index++) {
    targets[index] = values[index];
  }
}

const std::array<AggregateField, 10> kTrajectoryFields = {{
    {"frame_index", LogicalTypeId::BIGINT},
    {"speed", LogicalTypeId::DOUBLE},
    {"cv_jump", LogicalTypeId::DOUBLE},
    {"cv_jump_accel", LogicalTypeId::DOUBLE},
    {"rot_deg", LogicalTypeId::DOUBLE},
    {"rot_rate_dps", LogicalTypeId::DOUBLE},
    {"rot_jump_dps2", LogicalTypeId::DOUBLE},
    {"se3_trans", LogicalTypeId::DOUBLE},
    {"se3_rot_deg", LogicalTypeId::DOUBLE},
    {"recovery", LogicalTypeId::DOUBLE},
}};

const std::array<AggregateField, 16> kHandFields = {{
    {"frame_index", LogicalTypeId::BIGINT},
    {"max_residual", LogicalTypeId::DOUBLE},
    {"mean_residual", LogicalTypeId::DOUBLE},
    {"max_accel", LogicalTypeId::DOUBLE},
    {"max_step", LogicalTypeId::DOUBLE},
    {"max_speed", LogicalTypeId::DOUBLE},
    {"wrist_jump", LogicalTypeId::DOUBLE},
    {"shape_jump", LogicalTypeId::DOUBLE},
    {"bone_max_change", LogicalTypeId::DOUBLE},
    {"bone_mean_change", LogicalTypeId::DOUBLE},
    {"reversal_ratio", LogicalTypeId::DOUBLE},
    {"scale_ratio", LogicalTypeId::DOUBLE},
    {"abnormal_015", LogicalTypeId::DOUBLE},
    {"abnormal_030", LogicalTypeId::DOUBLE},
    {"abnormal_060", LogicalTypeId::DOUBLE},
    {"recovery", LogicalTypeId::DOUBLE},
}};

void WriteTrajectoryRow(Vector& fields, idx_t index, int64_t frame_index,
                        const TrajectorySmoothnessRow& row) {
  auto& entries = StructVector::GetEntries(fields);
  const auto count = index + 1;
  std::span<int64_t>(FlatVector::GetDataMutable<int64_t>(entries[0]), count)[index] = frame_index;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[1]), count)[index] = row.speed;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[2]), count)[index] = row.cv_jump;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[3]), count)[index] =
      row.cv_jump_accel;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[4]), count)[index] = row.rot_deg;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[5]), count)[index] =
      row.rot_rate_dps;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[6]), count)[index] =
      row.rot_jump_dps2;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[7]), count)[index] = row.se3_trans;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[8]), count)[index] = row.se3_rot_deg;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[9]), count)[index] = row.recovery;
}

void TrajectoryUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                      Vector& state_vector, idx_t count) {
  std::span<TrajectoryAggState* const> const states =
      AggregateStates<TrajectoryAggState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 3);
  duckdb::hyleon::types::BigIntColumnReader const timestamps(input_vectors[0]);
  duckdb::hyleon::types::DoubleListColumnReader positions(input_vectors[1], "position", kNan);
  duckdb::hyleon::types::DoubleListColumnReader orientations(input_vectors[2], "orientation", kNan);
  for (idx_t row = 0; row < count; row++) {
    if (timestamps.IsNull(row) || positions.IsNull(row) || orientations.IsNull(row)) {
      continue;
    }
    TrajectoryFrame frame;
    frame.t_ns = timestamps.Get(row);
    ReadDoubles(positions.Get(row), frame.position.data(), 3, "position");
    ReadDoubles(orientations.Get(row), frame.orientation.data(), 4, "orientation");
    AppendAggregateValue(*states[row], &TrajectoryAggState::frames, frame, input);
  }
}

void TrajectoryCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &TrajectoryAggState::frames);
}

void TrajectoryFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                        Vector& result, idx_t count, idx_t offset) {
  std::span<TrajectoryAggState* const> const states =
      AggregateStates<TrajectoryAggState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (state.count == 0) {
      duckdb::hyleon::types::SetRowNull(result, row + offset);
      continue;
    }
    std::vector<double> timestamps(state.count);
    std::vector<double> positions(state.count * 3);
    std::vector<double> quaternions(state.count * 4);
    std::span<TrajectoryFrame const> const frames(state.frames, state.count);
    for (idx_t frame = 0; frame < state.count; frame++) {
      timestamps[frame] = static_cast<double>(frames[frame].t_ns) / 1e9;
      for (idx_t axis = 0; axis < 3; axis++) {
        positions[frame * 3 + axis] = std::span(frames[frame].position)[axis];
      }
      for (idx_t axis = 0; axis < 4; axis++) {
        quaternions[frame * 4 + axis] = std::span(frames[frame].orientation)[axis];
      }
    }
    const auto rows = TrajectorySmoothness(timestamps, positions, quaternions);
    const auto start = duckdb::hyleon::types::WriteStructListRow(result, row + offset);
    const auto row_count = rows.size();
    ListVector::Reserve(result, start + row_count);
    auto& fields = ListVector::GetChildMutable(result);
    for (idx_t index = 0; index < row_count; index++) {
      WriteTrajectoryRow(fields, start + index, static_cast<int64_t>(index), rows[index]);
    }
    duckdb::hyleon::types::WriteStructListTail(result, row + offset, start, row_count);
  }
}

void WriteHandRow(Vector& fields, idx_t index, int64_t frame_index, const HandSmoothnessRow& row) {
  auto& entries = StructVector::GetEntries(fields);
  const auto count = index + 1;
  std::span<int64_t>(FlatVector::GetDataMutable<int64_t>(entries[0]), count)[index] = frame_index;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[1]), count)[index] =
      row.max_residual;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[2]), count)[index] =
      row.mean_residual;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[3]), count)[index] = row.max_accel;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[4]), count)[index] = row.max_step;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[5]), count)[index] = row.max_speed;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[6]), count)[index] = row.wrist_jump;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[7]), count)[index] = row.shape_jump;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[8]), count)[index] =
      row.bone_max_change;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[9]), count)[index] =
      row.bone_mean_change;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[10]), count)[index] =
      row.reversal_ratio;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[11]), count)[index] =
      row.scale_ratio;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[12]), count)[index] =
      row.abnormal_015;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[13]), count)[index] =
      row.abnormal_030;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[14]), count)[index] =
      row.abnormal_060;
  std::span<double>(FlatVector::GetDataMutable<double>(entries[15]), count)[index] = row.recovery;
}

void HandUpdate(Vector* inputs, AggregateInputData& input, [[maybe_unused]] idx_t input_count,
                Vector& state_vector, idx_t count) {
  std::span<HandAggState* const> const states = AggregateStates<HandAggState>(state_vector, count);
  std::span<Vector> const input_vectors(inputs, 3);
  duckdb::hyleon::types::BigIntColumnReader const timestamps(input_vectors[0]);
  duckdb::hyleon::types::DoubleListColumnReader keypoints(input_vectors[1], "keypoints", kNan);
  duckdb::hyleon::types::BooleanColumnReader const valid(input_vectors[2]);
  for (idx_t row = 0; row < count; row++) {
    if (timestamps.IsNull(row) || keypoints.IsNull(row)) {
      continue;
    }
    HandFrame frame;
    frame.t_ns = timestamps.Get(row);
    ReadDoubles(keypoints.Get(row), frame.keypoints.data(), 63, "keypoints");
    frame.valid = !valid.IsNull(row) && valid.Get(row);
    AppendAggregateValue(*states[row], &HandAggState::frames, frame, input);
  }
}

void HandCombine(Vector& source, Vector& target, AggregateInputData& input, idx_t count) {
  CombineState(source, target, input, count, &HandAggState::frames);
}

void HandFinalize(Vector& state_vector, [[maybe_unused]] AggregateFinalizeInputData& input,
                  Vector& result, idx_t count, idx_t offset) {
  std::span<HandAggState* const> const states = AggregateStates<HandAggState>(state_vector, count);
  for (idx_t row = 0; row < count; row++) {
    auto& state = *states[row];
    if (state.count == 0) {
      duckdb::hyleon::types::SetRowNull(result, row + offset);
      continue;
    }
    std::vector<double> timestamps(state.count);
    std::vector<double> keypoints(state.count * 63);
    std::vector<bool> valid(state.count);
    std::span<HandFrame const> const frames(state.frames, state.count);
    for (idx_t frame = 0; frame < state.count; frame++) {
      timestamps[frame] = static_cast<double>(frames[frame].t_ns) / 1e9;
      valid[frame] = frames[frame].valid;
      for (idx_t coordinate = 0; coordinate < 63; coordinate++) {
        keypoints[frame * 63 + coordinate] = std::span(frames[frame].keypoints)[coordinate];
      }
    }
    const auto rows = HandSmoothness(timestamps, keypoints, valid);
    const auto start = duckdb::hyleon::types::WriteStructListRow(result, row + offset);
    const auto row_count = rows.size();
    ListVector::Reserve(result, start + row_count);
    auto& fields = ListVector::GetChildMutable(result);
    for (idx_t index = 0; index < row_count; index++) {
      WriteHandRow(fields, start + index, static_cast<int64_t>(index), rows[index]);
    }
    duckdb::hyleon::types::WriteStructListTail(result, row + offset, start, row_count);
  }
}

}

void RegisterQualityAggregates(ExtensionLoader& loader) {
  AggregateFunction const trajectory(
      Identifier("trajectory_smoothness"),
      {LogicalType::TIMESTAMP_NS, LogicalType::LIST(LogicalType::DOUBLE),
       LogicalType::LIST(LogicalType::DOUBLE)},
      LogicalType::LIST(AggregateStructType(kTrajectoryFields)),
      AggregateStateSize<TrajectoryAggState>, AggregateStateInit<TrajectoryAggState>,
      TrajectoryUpdate, TrajectoryCombine, TrajectoryFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(trajectory);

  AggregateFunction const hand(
      Identifier("hand_keypoints_smoothness"),
      {LogicalType::TIMESTAMP_NS, LogicalType::LIST(LogicalType::DOUBLE), LogicalType::BOOLEAN},
      LogicalType::LIST(AggregateStructType(kHandFields)), AggregateStateSize<HandAggState>,
      AggregateStateInit<HandAggState>, HandUpdate, HandCombine, HandFinalize,
      FunctionNullHandling::SPECIAL_HANDLING);
  loader.RegisterFunction(hand);
}

}
