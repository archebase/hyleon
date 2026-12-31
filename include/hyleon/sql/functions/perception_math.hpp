#pragma once

#include <vector>

#include "hyleon/types/hyleon_types.hpp"

namespace hyleon::sql {

using hyleon::types::CameraInfoValue;
using hyleon::types::ImageValue;

ImageValue DepthFromDisparity(const ImageValue& disparity, double focal, double baseline_m);

struct DepthValidStatsValue {
  double valid_ratio = 0;
  double zero_ratio = 0;
  double edge_density = 0;
};
DepthValidStatsValue DepthValidStats(const ImageValue& depth, int64_t min_mm, int64_t max_mm);

double CameraReprojectionError(const std::vector<double>& kp2d, const std::vector<double>& kp3d,
                               const CameraInfoValue& camera);

}
