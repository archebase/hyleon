#pragma once

#include <cstdint>

#include "duckdb/common/common.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"

namespace hyleon::sql {

using duckdb::Expression;
using duckdb::LogicalGet;
using duckdb::unique_ptr;
using duckdb::vector;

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
