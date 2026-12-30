#include "duckdb/hyleon/functions/algorithm/algorithm_jobs.hpp"

#include "duckdb/hyleon/functions/algorithm/algorithm_framing.hpp"

namespace duckdb::hyleon::functions::algorithm {
namespace {

AlgorithmJobSpec HandPoseSpec() {
  AlgorithmJobSpec spec;
  spec.kind = AlgorithmJobKind::HandPose;
  spec.inputs = {{"frame_index", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                 {"log_time_ns", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                 {"data", LogicalType::BLOB, AlgorithmFieldType::BLOB}};
  spec.outputs = {{"frame_index", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                  {"log_time_ns", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                  {"hand", LogicalType::VARCHAR, AlgorithmFieldType::STRING},
                  {"keypoint_index", LogicalType::INTEGER, AlgorithmFieldType::INT64},
                  {"x", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"y", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"z", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"u", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"v", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"score", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"valid", LogicalType::BOOLEAN, AlgorithmFieldType::BOOLEAN}};
  return spec;
}

AlgorithmJobSpec StereoDepthSpec() {
  AlgorithmJobSpec spec;
  spec.kind = AlgorithmJobKind::StereoDepth;
  spec.inputs = {{"frame_index", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                 {"log_time_ns", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                 {"left", LogicalType::BLOB, AlgorithmFieldType::BLOB},
                 {"right", LogicalType::BLOB, AlgorithmFieldType::BLOB},
                 {"intrinsics", LogicalType::VARCHAR, AlgorithmFieldType::STRING}};
  spec.outputs = {{"frame_index", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                  {"log_time_ns", LogicalType::BIGINT, AlgorithmFieldType::INT64},
                  {"width", LogicalType::INTEGER, AlgorithmFieldType::INT64},
                  {"height", LogicalType::INTEGER, AlgorithmFieldType::INT64},
                  {"valid_ratio", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"min_depth", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"max_depth", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"mean_depth", LogicalType::DOUBLE, AlgorithmFieldType::DOUBLE},
                  {"payload", LogicalType::BLOB, AlgorithmFieldType::BLOB}};
  return spec;
}

AlgorithmJobSpec GenericSpec() {
  AlgorithmJobSpec spec;
  spec.kind = AlgorithmJobKind::GENERIC;
  spec.inputs = {{"name", LogicalType::VARCHAR, AlgorithmFieldType::STRING},
                 {"value", LogicalType::JSON(), AlgorithmFieldType::STRING},
                 {"blob", LogicalType::BLOB, AlgorithmFieldType::BLOB}};
  spec.outputs = {{"name", LogicalType::VARCHAR, AlgorithmFieldType::STRING},
                  {"kind", LogicalType::VARCHAR, AlgorithmFieldType::STRING},
                  {"value", LogicalType::JSON(), AlgorithmFieldType::STRING},
                  {"blob", LogicalType::BLOB, AlgorithmFieldType::BLOB}};
  return spec;
}

}

const AlgorithmJobSpec& AlgorithmSpecFor(const string& job) {
  static const AlgorithmJobSpec hand_pose = HandPoseSpec();
  static const AlgorithmJobSpec stereo_depth = StereoDepthSpec();
  static const AlgorithmJobSpec generic = GenericSpec();
  if (job == "hand-pose") {
    return hand_pose;
  }
  if (job == "stereo-depth") {
    return stereo_depth;
  }
  return generic;
}

vector<LogicalType> AlgorithmInputTypes(const AlgorithmJobSpec& spec) {
  vector<LogicalType> types;
  types.reserve(spec.inputs.size());
  for (const auto& column : spec.inputs) {
    types.push_back(column.type);
  }
  return types;
}

vector<LogicalType> AlgorithmOutputTypes(const AlgorithmJobSpec& spec) {
  vector<LogicalType> types;
  types.reserve(spec.outputs.size());
  for (const auto& column : spec.outputs) {
    types.push_back(column.type);
  }
  return types;
}

vector<Identifier> AlgorithmOutputNames(const AlgorithmJobSpec& spec) {
  vector<Identifier> names;
  names.reserve(spec.outputs.size());
  for (const auto& column : spec.outputs) {
    names.emplace_back(column.name);
  }
  return names;
}

}
