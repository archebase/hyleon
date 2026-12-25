#pragma once

#include <vector>

#include "algorithm_framing.hpp"
#include "duckdb.hpp"

namespace duckdb::physical_ai {

enum class AlgorithmJobKind : uint8_t {
  HAND_POSE,
  STEREO_DEPTH,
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
