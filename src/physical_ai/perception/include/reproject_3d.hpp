#pragma once

#include "physical_ai_types.hpp"

#include <vector>

namespace duckdb::physical_ai {

struct DepthPoint {
  double x = 0;
  double y = 0;
  double z = 0;
  int64_t depth_mm = 0;
};

std::vector<DepthPoint> ReprojectImageTo3D(const ImageValue& depth, const CameraInfoValue& camera,
                                           const PoseValue& pose);

}
