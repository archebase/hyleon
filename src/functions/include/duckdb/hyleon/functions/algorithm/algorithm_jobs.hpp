#pragma once

#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_framing.hpp"

namespace duckdb::hyleon::functions::algorithm {

enum class AlgorithmJobKind : uint8_t {
  HandPose,
  StereoDepth,
  GENERIC,
};

struct AlgorithmColumn {
  const char* name;
  LogicalType type;
  AlgorithmFieldType wire_type;
};

struct AlgorithmJobSpec {
  AlgorithmJobKind kind = AlgorithmJobKind::GENERIC;
  vector<AlgorithmColumn> inputs;
  vector<AlgorithmColumn> outputs;
};

const AlgorithmJobSpec& AlgorithmSpecFor(const string& job);

vector<LogicalType> AlgorithmInputTypes(const AlgorithmJobSpec& spec);

vector<LogicalType> AlgorithmOutputTypes(const AlgorithmJobSpec& spec);
vector<Identifier> AlgorithmOutputNames(const AlgorithmJobSpec& spec);

}
