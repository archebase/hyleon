#pragma once

#include <cstdint>
#include <utility>
#include <vector>

namespace hyleon::sql {

std::vector<std::pair<int64_t, int64_t>> MatchStamps(const std::vector<int64_t>& reference,
                                                     const std::vector<int64_t>& candidate,
                                                     int64_t tolerance_ns);

}
