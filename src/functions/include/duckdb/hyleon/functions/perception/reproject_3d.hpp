#pragma once

#include "duckdb/hyleon/types/hyleon_types.hpp"

#include <vector>
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::perception {

struct DepthPoint {
  double x = 0;
  double y = 0;
  double z = 0;
  int64_t depth_mm = 0;
};

std::vector<DepthPoint> ReprojectImageTo3D(const ImageValue& depth, const CameraInfoValue& camera,
                                           const PoseValue& pose);

}
