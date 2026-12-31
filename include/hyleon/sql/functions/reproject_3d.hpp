#pragma once

#include "hyleon/types/hyleon_types.hpp"

#include <vector>

namespace hyleon::sql {

using hyleon::types::CameraInfoValue;
using hyleon::types::ImageValue;
using hyleon::types::PoseValue;

struct DepthPoint {
  double x = 0;
  double y = 0;
  double z = 0;
  int64_t depth_mm = 0;
};

std::vector<DepthPoint> ReprojectImageTo3D(const ImageValue& depth, const CameraInfoValue& camera,
                                           const PoseValue& pose);

}
