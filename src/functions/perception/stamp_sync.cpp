#include "duckdb/hyleon/functions/perception/stamp_sync.hpp"

#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"

namespace duckdb::hyleon::functions::perception {

namespace {

void RequireAscending(const std::vector<int64_t>& stamps, const char* argument) {
  for (idx_t index = 1; index < stamps.size(); index++) {
    if (stamps[index] < stamps[index - 1]) {
      throw InvalidInputException(
          "the %s nanosecond timestamps must be sorted in ascending order, but %lld comes "
          "after %lld",
          argument, stamps[index], stamps[index - 1]);
    }
  }
}

uint64_t StampDistance(int64_t reference_stamp, int64_t candidate_stamp) {
  const auto reference_bits = static_cast<uint64_t>(reference_stamp);
  const auto candidate_bits = static_cast<uint64_t>(candidate_stamp);
  return reference_stamp < candidate_stamp ? candidate_bits - reference_bits
                                           : reference_bits - candidate_bits;
}

}

std::vector<std::pair<int64_t, int64_t>> MatchStamps(const std::vector<int64_t>& reference,
                                                     const std::vector<int64_t>& candidate,
                                                     int64_t tolerance_ns) {
  if (tolerance_ns < 0) {
    throw InvalidInputException("the tolerance must not be negative, %lld given", tolerance_ns);
  }
  RequireAscending(reference, "reference");
  RequireAscending(candidate, "candidate");
  std::vector<std::pair<int64_t, int64_t>> pairs;
  idx_t reference_index = 0;
  idx_t candidate_index = 0;
  while (reference_index < reference.size() && candidate_index < candidate.size()) {
    const auto reference_stamp = reference[reference_index];
    const auto candidate_stamp = candidate[candidate_index];
    const bool within_tolerance =
        StampDistance(reference_stamp, candidate_stamp) <= static_cast<uint64_t>(tolerance_ns);
    if (within_tolerance) {
      pairs.emplace_back(static_cast<int64_t>(reference_index),
                         static_cast<int64_t>(candidate_index));
      reference_index++;
      candidate_index++;
    } else if (reference_stamp < candidate_stamp) {
      reference_index++;
    } else {
      candidate_index++;
    }
  }
  return pairs;
}

}
