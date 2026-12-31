#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "duckdb/function/scalar_function.hpp"

namespace hyleon::pgwire {

struct IntegerWeightBand {
  int weight;
  int64_t power;
};

inline constexpr std::array<IntegerWeightBand, 4> kIntegerWeightBands = {{
    {4, 10000000000000000LL},
    {3, 1000000000000LL},
    {2, 100000000LL},
    {1, 10000LL},
}};

struct IntegerQuotientScaleStep {
  int weight;
  int scale;
};

inline constexpr int kIntegerQuotientScaleStep = 4;
inline constexpr int kIntegerQuotientScaleBase = 16;
inline constexpr int kIntegerQuotientLowestWeight = -5;
inline constexpr int kIntegerQuotientHighestWeight = 4;
inline constexpr int kIntegerQuotientDefaultScale = 20;
inline constexpr int kIntegerQuotientMaximumScale =
    kIntegerQuotientScaleBase - kIntegerQuotientScaleStep * kIntegerQuotientLowestWeight;

inline std::vector<IntegerQuotientScaleStep> IntegerQuotientScaleSteps(int minimum_scale,
                                                                       int maximum_scale) {
  std::vector<IntegerQuotientScaleStep> steps;
  for (int weight = kIntegerQuotientLowestWeight; weight <= kIntegerQuotientHighestWeight;
       weight++) {
    const int scale = kIntegerQuotientScaleBase - kIntegerQuotientScaleStep * weight;
    if (scale < minimum_scale || scale > maximum_scale) {
      continue;
    }
    steps.push_back({weight, scale});
  }
  return steps;
}

struct IntegerOperand {
  std::string value;
  std::string scale;
  bool numeric;
};

std::string DecimalScale(const std::string& value);
std::string CheckedIntegerValue(const std::string& value);
std::string ExactIntegerQuotient(const IntegerOperand& left, const IntegerOperand& right,
                                 std::optional<int> round_scale);
struct ChainedRoundInput {
  std::string numerator;
  std::string count;
  std::string divisor;
  std::string maximum_count;
  int divisor_scale;
  int round_scale;
};

std::string BoundedChainedRound(const ChainedRoundInput& input);
duckdb::ScalarFunction IntegralSumQuotientFunction();

}
