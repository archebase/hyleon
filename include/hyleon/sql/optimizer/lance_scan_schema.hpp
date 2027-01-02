#pragma once

#include <string>
#include <vector>

#include "duckdb/common/types.hpp"

namespace hyleon::sql {

// Read-only view of the Lance scan schema used by pushdown/IR encoders. It
// deliberately avoids depending on the operator bind-data type so that the
// pushdown layer does not need to know about operator execution state.
struct LanceScanSchema {
  const duckdb::vector<std::string>& names;
  const duckdb::vector<duckdb::LogicalType>& types;
};

}  // namespace hyleon::sql
