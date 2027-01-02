#pragma once

#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {
class LogicalFilter;
class LogicalGet;
class Expression;
}  // namespace duckdb

namespace hyleon::sql {

using duckdb::LogicalFilter;
using duckdb::LogicalGet;
using duckdb::LogicalOperator;
using duckdb::OptimizerExtensionInput;
using duckdb::unique_ptr;
using duckdb::vector;

struct LanceScanBindData;

struct LanceScanUnder {
  LogicalGet* get = nullptr;
  LanceScanBindData* bind = nullptr;
  vector<LogicalFilter*> filters;
  vector<const vector<unique_ptr<duckdb::Expression>>*> projections;
};

LanceScanUnder FindLanceScanUnder(LogicalOperator& top, bool through_filters);
void LanceExecPushdownOptimizer(OptimizerExtensionInput& input, unique_ptr<LogicalOperator>& plan);

}  // namespace hyleon::sql
