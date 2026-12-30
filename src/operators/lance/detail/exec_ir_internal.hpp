#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"

namespace duckdb::hyleon::operators::lance {

enum class ExecIrAggFunc : uint8_t {
  SUM = 1,
  COUNT = 2,
  CountStar = 3,
  MIN = 4,
  MAX = 5,
  AVG = 6,
};

struct ExecIrExprSink {
  string* out;
  unordered_set<idx_t>* out_col_idxs;
};

struct ExecIrExprScope {
  const LogicalGet* scan_get;
  const LanceScanBindData* scan_bind;
  const vector<const vector<unique_ptr<Expression>>*>* projection_stack;
  idx_t projection_stack_offset;
};

bool TryEncodeOutputTypeHint(const LogicalType& type, string& out);

bool TryMapAggName(const Identifier& raw_name, const vector<unique_ptr<Expression>>& children,
                   bool aggregate, ExecIrAggFunc& out);

bool TryEncodeExecExpr(const ExecIrExprScope& scope, const Expression& expr, int64_t depth,
                       const ExecIrExprSink& sink);

}  // namespace duckdb::hyleon::operators::lance
