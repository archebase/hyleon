#pragma once

#include <cstdint>

#include "duckdb.hpp"

namespace hyleon::sql {

using duckdb::LogicalType;
using duckdb::Value;
using std::string;

enum class LanceUpdateExprIRTag : uint8_t {
  ColumnRef = 1,
  LITERAL = 2,
  CAST = 3,
  BINARY = 4,
  COMPARISON = 5,
  CONJUNCTION = 6,
  NOT = 7,
  ScalarFunction = 8,
  CASE = 9,
  IsNull = 10,
  IsNotNull = 11,
  InList = 12,
  LIKE = 13,
  REGEXP = 14,
};

namespace lance_expr_ir {

void EncodeLiteral(const Value& value, int64_t depth, string& out);
void EncodeTypeHint(const LogicalType& type, int64_t depth, string& out);

}  // namespace lance_expr_ir

}  // namespace hyleon::sql
