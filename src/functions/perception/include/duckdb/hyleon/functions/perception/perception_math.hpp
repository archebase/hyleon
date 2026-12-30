#pragma once

#include <vector>

#include "duckdb/hyleon/types/hyleon_types.hpp"
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::perception {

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
