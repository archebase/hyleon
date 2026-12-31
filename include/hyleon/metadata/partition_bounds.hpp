#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace hyleon::metadata {

struct PartitionRange {
  int64_t lower = 0;
  int64_t upper = 0;
};

class PartitionBoundsError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

inline void ValidatePartitionRanges(const std::vector<PartitionRange>& ranges) {
  for (size_t i = 0; i < ranges.size(); i++) {
    if (ranges[i].lower >= ranges[i].upper) {
      throw PartitionBoundsError("partition range must have lower < upper");
    }
    if (i > 0 && ranges[i - 1].upper > ranges[i].lower) {
      throw PartitionBoundsError("partition ranges must be ordered and non-overlapping");
    }
  }
}

inline std::vector<PartitionRange> SelectPartitionRanges(const std::vector<PartitionRange>& ranges,
                                                         std::optional<int64_t> lower,
                                                         std::optional<int64_t> upper) {
  ValidatePartitionRanges(ranges);
  if (lower.has_value() && upper.has_value() && *lower > *upper) {
    throw PartitionBoundsError("partition predicate has lower > upper");
  }
  std::vector<PartitionRange> selected;
  for (const auto& range : ranges) {
    if (lower.has_value() && range.upper <= *lower) {
      continue;
    }
    if (upper.has_value() && range.lower > *upper) {
      continue;
    }
    selected.push_back(range);
  }
  return selected;
}

}
