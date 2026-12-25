#pragma once

#include <cstdint>

#include "duckdb.hpp"

namespace duckdb {

enum class LanceUpdateExprIRTag : uint8_t {
  COLUMN_REF = 1,
  LITERAL = 2,
  CAST = 3,
  BINARY = 4,
  COMPARISON = 5,
  CONJUNCTION = 6,
  NOT = 7,
  SCALAR_FUNCTION = 8,
  CASE = 9,
  IS_NULL = 10,
  IS_NOT_NULL = 11,
  IN_LIST = 12,
  LIKE = 13,
  REGEXP = 14,
};

namespace lance_expr_ir {

void EncodeLiteral(const Value& value, int64_t depth, string& out);
void EncodeTypeHint(const LogicalType& type, int64_t depth, string& out);

}

}
