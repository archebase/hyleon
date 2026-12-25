#pragma once

#include <cstdint>

#include "duckdb/common/common.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "mcap_episode.hpp"

namespace duckdb::physical_ai {

struct TimeWindow {
  uint64_t start_ns = 0;
  bool has_start = false;
  uint64_t end_ns = 0;
  bool has_end = false;
};

McapTimeWindow Bounds(const TimeWindow& window);

void ExtractTimeWindow(const LogicalGet& get, const vector<unique_ptr<Expression>>& filters,
                       idx_t column_index, TimeWindow& window);

}
