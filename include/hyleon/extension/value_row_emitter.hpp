#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"

namespace hyleon::extension {

using duckdb::DataChunk;
using duckdb::idx_t;
using duckdb::InternalException;
using duckdb::Value;
using duckdb::vector;

inline void RequireRowValueCount(const vector<Value>& row, idx_t columns, const char* function) {
  if (row.size() != columns) {
    throw InternalException("%s emitted a row of %llu values into %llu columns", function,
                            static_cast<uint64_t>(row.size()), static_cast<uint64_t>(columns));
  }
}

inline void SetRowValues(DataChunk& output, idx_t row_index, const vector<Value>& row,
                         const char* function) {
  const idx_t columns = output.ColumnCount();
  RequireRowValueCount(row, columns, function);
  for (idx_t column = 0; column < columns; column++) {
    output.data[column].SetValue(row_index, row[column]);
  }
}

template <class ROWS>
idx_t EmitValueRows(DataChunk& output, const ROWS& rows, idx_t& next, const char* function) {
  const idx_t capacity = output.GetCapacity();
  idx_t produced = 0;
  while (produced < capacity && next < rows.size()) {
    SetRowValues(output, produced, rows[next++], function);
    produced++;
  }
  output.SetChildCardinality(produced);
  return produced;
}

}
