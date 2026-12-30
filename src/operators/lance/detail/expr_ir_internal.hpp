#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/logical_operator.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir_complex.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"

namespace duckdb::hyleon::operators::lance {

enum class LanceUpdateExprIRBinaryOp : uint8_t {
  ADD = 1,
  SUB = 2,
  MUL = 3,
  DIV = 4,
};

enum class LanceUpdateExprIRComparisonOp : uint8_t {
  EQ = 0,
  NotEq = 1,
  LT = 2,
  LtEq = 3,
  GT = 4,
  GtEq = 5,
  DistinctFrom = 6,
  NotDistinctFrom = 7,
};

enum class LanceUpdateExprIRConjunctionOp : uint8_t {
  AND = 1,
  OR = 2,
};

void EncodeColumnRef(const vector<string>& segments, string& out);
void EncodeColumnRef(const string& name, string& out);
void EncodeComparisonOp(ExpressionType type, uint8_t& out);
void EncodeUnaryNode(LanceUpdateExprIRTag tag, const string& child, string& out);
void EncodeBinaryNode(uint8_t op, const string& lhs, const string& rhs, string& out);
void EncodeComparisonNode(uint8_t op, const string& lhs, const string& rhs, string& out);
void EncodeConjunctionNode(LanceUpdateExprIRConjunctionOp op, const vector<string>& children,
                           string& out);
void EncodeFunctionNode(const string& name, const vector<string>& args, string& out);
void EncodeCaseNode(const vector<std::pair<string, string>>& checks, const string& else_ir,
                    string& out);
const Expression& ChildExpr(const vector<unique_ptr<Expression>>& children, idx_t index,
                            const char* message);
void EncodeUpdateExprNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const LogicalOperator& expression_scope, const Expression& expr,
                          int64_t depth, string& out);

}  // namespace duckdb::hyleon::operators::lance
