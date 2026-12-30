#pragma once

#include <utility>

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/scalar_function.hpp"

#include "duckdb/hyleon/types/hyleon_types.hpp"
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension {

inline bool ScalarRowIsNull(const DataChunk& args, idx_t row, idx_t required_columns) {
  for (idx_t column = 0; column < required_columns; column++) {
    if (RowIsNull(args, column, row)) {
      return true;
    }
  }
  return false;
}

template <class COMPUTE>
void ForEachNonNullScalarRow(DataChunk& args, idx_t required_columns, Vector& result,
                             const COMPUTE& compute) {
  for (idx_t row = 0; row < args.size(); row++) {
    if (ScalarRowIsNull(args, row, required_columns)) {
      SetRowNull(result, row);
      continue;
    }
    compute(row);
  }
}

inline ScalarFunction MakeScalarFunction(
    const string& name, vector<LogicalType> arguments, LogicalType return_type,
    scalar_function_t callback, FunctionStability stability = FunctionStability::CONSISTENT) {
  ScalarFunction function(Identifier(name), std::move(arguments), std::move(return_type),
                          std::move(callback));
  function.SetStability(stability);
  function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
  function.SetFallible();
  return function;
}

}
