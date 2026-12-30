#include "duckdb/hyleon/operators/lance/expr_ir.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir_complex.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/text/ascii_case.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>
#include "detail/expr_ir_internal.hpp"

namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::operators::lance {

bool LanceExprIRSupportsLogicalType(const LogicalType& type) {
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::FLOAT:
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::VARCHAR:
    case LogicalTypeId::DATE:
    case LogicalTypeId::TIMESTAMP:
    case LogicalTypeId::TIMESTAMP_SEC:
    case LogicalTypeId::TIMESTAMP_MS:
    case LogicalTypeId::TIMESTAMP_NS:
    case LogicalTypeId::TIMESTAMP_TZ:
    case LogicalTypeId::DECIMAL:
    case LogicalTypeId::STRUCT:
      return true;
    default:
      return false;
  }
}

static constexpr std::array<char, 4> kLanceExprIrMagic = {'L', 'U', 'E', '1'};

static constexpr uint8_t kLanceExprIrLikeFlagCaseInsensitive = 1;
static constexpr uint8_t kLanceExprIrLikeFlagHasEscape = 2;

string EncodeMessage(const string& root) {
  string out;
  out.append(kLanceExprIrMagic.data(), kLanceExprIrMagic.size());
  out.append(root);
  return out;
}

void EncodeColumnRef(const vector<string>& segments, string& out) {
  if (segments.empty()) {
    throw NotImplementedException("Lance expression IR does not support empty column paths");
  }
  for (const auto& segment : segments) {
    if (segment.empty()) {
      throw NotImplementedException(
          "Lance expression IR does not support empty column path segments");
    }
  }
  const auto segment_count = MakeU32(segments.size(), "ExprIR column path segments");
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::ColumnRef));
  WriteU32(out, segment_count);
  for (const auto& segment : segments) {
    WriteLenPrefixedBytes(out, segment);
  }
}

void EncodeColumnRef(const string& name, string& out) {
  EncodeColumnRef(vector<string>{name}, out);
}

void EncodeComparisonOp(ExpressionType type, uint8_t& out) {
  switch (type) {
    case ExpressionType::COMPARE_EQUAL:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::EQ);
      return;
    case ExpressionType::COMPARE_NOTEQUAL:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::NotEq);
      return;
    case ExpressionType::COMPARE_LESSTHAN:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::LT);
      return;
    case ExpressionType::COMPARE_LESSTHANOREQUALTO:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::LtEq);
      return;
    case ExpressionType::COMPARE_GREATERTHAN:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::GT);
      return;
    case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::GtEq);
      return;
    case ExpressionType::COMPARE_DISTINCT_FROM:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::DistinctFrom);
      return;
    case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
      out = static_cast<uint8_t>(LanceUpdateExprIRComparisonOp::NotDistinctFrom);
      return;
    default:
      throw NotImplementedException(
          "Lance UPDATE does not support comparison operator %s in SET "
          "expressions",
          ExpressionTypeToString(type));
  }
}

void EncodeUpdateExprNode(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                          const LogicalOperator& expression_scope, const Expression& expr,
                          int64_t depth, string& out);

const Expression& ChildExpr(const vector<unique_ptr<Expression>>& children, idx_t index,
                            const char* message) {
  if (index >= children.size()) {
    throw InternalException(message);
  }
  const auto& child = children[index];
  if (child == nullptr) {
    throw InternalException(message);
  }
  return *child;
}

void EncodeUnaryNode(LanceUpdateExprIRTag tag, const string& child, string& out) {
  out.clear();
  WriteU8(out, static_cast<uint8_t>(tag));
  WriteLenPrefixedBytes(out, child);
}

void EncodeCastNode(const string& child, const LogicalType& target_type, string& out) {
  string type_ir;
  lance_expr_ir::EncodeTypeHint(target_type, 0, type_ir);
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::CAST));
  out.append(type_ir);
  WriteLenPrefixedBytes(out, child);
}

void EncodeBinaryNode(uint8_t op, const string& lhs, const string& rhs, string& out) {
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::BINARY));
  WriteU8(out, op);
  WriteLenPrefixedBytes(out, lhs);
  WriteLenPrefixedBytes(out, rhs);
}

void EncodeComparisonNode(uint8_t op, const string& lhs, const string& rhs, string& out) {
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::COMPARISON));
  WriteU8(out, op);
  WriteLenPrefixedBytes(out, lhs);
  WriteLenPrefixedBytes(out, rhs);
}

void EncodeInListNode(bool negated, const string& expr, const vector<string>& list, string& out) {
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::InList));
  WriteU8(out, negated ? 1 : 0);
  WriteLenPrefixedBytes(out, expr);
  WriteU32Count(out, list.size(), "UpdateExprIR IN list items");
  for (const auto& item : list) {
    WriteLenPrefixedBytes(out, item);
  }
}

void EncodeConjunctionNode(LanceUpdateExprIRConjunctionOp op, const vector<string>& children,
                           string& out) {
  if (children.empty()) {
    throw InternalException("UpdateExprIR conjunction requires children");
  }
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::CONJUNCTION));
  WriteU8(out, static_cast<uint8_t>(op));
  WriteU32Count(out, children.size(), "UpdateExprIR conjunction children");
  for (const auto& child : children) {
    WriteLenPrefixedBytes(out, child);
  }
}

void EncodeFunctionNode(const string& name, const vector<string>& args, string& out) {
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::ScalarFunction));
  WriteLenPrefixedBytes(out, ::hyleon::common::text::FoldAscii(name));
  WriteU32Count(out, args.size(), "UpdateExprIR function arguments");
  for (const auto& arg : args) {
    WriteLenPrefixedBytes(out, arg);
  }
}

void EncodeLikeNode(bool case_insensitive, bool has_escape, uint8_t escape_char, const string& expr,
                    const string& pattern, string& out) {
  if (has_escape && escape_char != static_cast<uint8_t>('\\')) {
    throw InvalidInputException(
        "ExprIR LIKE accepts only the backslash escape character, the Lance scan planner refuses "
        "every other value");
  }
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::LIKE));
  uint8_t flags = 0;
  if (case_insensitive) {
    flags |= kLanceExprIrLikeFlagCaseInsensitive;
  }
  if (has_escape) {
    flags |= kLanceExprIrLikeFlagHasEscape;
  }
  WriteU8(out, flags);
  WriteLenPrefixedBytes(out, expr);
  WriteLenPrefixedBytes(out, pattern);
  if (has_escape) {
    WriteU8(out, escape_char);
  }
}

void EncodeRegexpNode(uint8_t mode, bool has_flags, const string& expr, const string& pattern,
                      const string& flags, string& out) {
  if (mode != kLanceExprIrRegexpModePartialMatch && mode != kLanceExprIrRegexpModeFullMatch) {
    throw InvalidInputException("ExprIR regexp mode is invalid");
  }
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::REGEXP));
  WriteU8(out, mode);
  WriteU8(out, has_flags ? 1 : 0);
  WriteLenPrefixedBytes(out, expr);
  WriteLenPrefixedBytes(out, pattern);
  if (has_flags) {
    WriteLenPrefixedBytes(out, flags);
  }
}

void EncodeCaseNode(const vector<std::pair<string, string>>& checks, const string& else_ir,
                    string& out) {
  if (checks.empty()) {
    throw NotImplementedException("Lance UPDATE does not support CASE without WHEN clauses");
  }
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::CASE));
  WriteU32Count(out, checks.size(), "UpdateExprIR CASE branches");
  for (const auto& check : checks) {
    WriteLenPrefixedBytes(out, check.first);
    WriteLenPrefixedBytes(out, check.second);
  }
  WriteU8(out, 1);
  WriteLenPrefixedBytes(out, else_ir);
}

void LanceCheckExprIRNestingDepth(int64_t depth, const char* ir_name) {
  if (depth > static_cast<int64_t>(kLanceExprIrMaxNestingDepth)) {
    throw InvalidInputException(
        "%s expression nesting depth %lld exceeds the limit of %u; simplify the expression",
        ir_name, depth, kLanceExprIrMaxNestingDepth);
  }
}

bool TryEncodeLanceExprIRColumnRef(const vector<string>& segments, string& out_ir) {
  return LanceProbeAllows([&] { EncodeColumnRef(segments, out_ir); });
}

bool TryEncodeLanceExprIRCast(const string& child, const LogicalType& target_type, string& out_ir) {
  return LanceProbeAllows([&] { EncodeCastNode(child, target_type, out_ir); });
}

bool TryEncodeLanceExprIRLiteral(const Value& value, string& out_ir) {
  return LanceProbeAllows([&] { lance_expr_ir::EncodeLiteral(value, 0, out_ir); });
}

bool TryEncodeLanceExprIRComparisonOp(ExpressionType type, uint8_t& out_op) {
  return LanceProbeAllows([&] { EncodeComparisonOp(type, out_op); });
}

bool TryEncodeLanceExprIRBinaryOp(const string& name, uint8_t& out_op) {
  const string lowered = ::hyleon::common::text::FoldAscii(name);
  if (lowered == "+" || lowered == "add") {
    out_op = static_cast<uint8_t>(LanceUpdateExprIRBinaryOp::ADD);
    return true;
  }
  if (lowered == "-" || lowered == "subtract") {
    out_op = static_cast<uint8_t>(LanceUpdateExprIRBinaryOp::SUB);
    return true;
  }
  if (lowered == "*" || lowered == "multiply") {
    out_op = static_cast<uint8_t>(LanceUpdateExprIRBinaryOp::MUL);
    return true;
  }
  if (lowered == "/" || lowered == "divide") {
    out_op = static_cast<uint8_t>(LanceUpdateExprIRBinaryOp::DIV);
    return true;
  }
  return false;
}

bool TryEncodeLanceExprIRAnd(const vector<string>& children, string& out_ir) {
  return LanceProbeAllows(
      [&] { EncodeConjunctionNode(LanceUpdateExprIRConjunctionOp::AND, children, out_ir); });
}

bool TryEncodeLanceExprIROr(const vector<string>& children, string& out_ir) {
  return LanceProbeAllows(
      [&] { EncodeConjunctionNode(LanceUpdateExprIRConjunctionOp::OR, children, out_ir); });
}

bool TryEncodeLanceExprIRNot(const string& child, string& out_ir) {
  return LanceProbeAllows([&] { EncodeUnaryNode(LanceUpdateExprIRTag::NOT, child, out_ir); });
}

bool TryEncodeLanceExprIRIsNull(const string& child, string& out_ir) {
  return LanceProbeAllows([&] { EncodeUnaryNode(LanceUpdateExprIRTag::IsNull, child, out_ir); });
}

bool TryEncodeLanceExprIRIsNotNull(const string& child, string& out_ir) {
  return LanceProbeAllows([&] { EncodeUnaryNode(LanceUpdateExprIRTag::IsNotNull, child, out_ir); });
}

bool TryEncodeLanceExprIRComparison(uint8_t op, const string& left, const string& right,
                                    string& out_ir) {
  return LanceProbeAllows([&] { EncodeComparisonNode(op, left, right, out_ir); });
}

bool TryEncodeLanceExprIRInList(bool negated, const string& expr, const vector<string>& list,
                                string& out_ir) {
  return LanceProbeAllows([&] { EncodeInListNode(negated, expr, list, out_ir); });
}

bool TryEncodeLanceExprIRScalarFunction(const string& name, const vector<string>& args,
                                        string& out_ir) {
  return LanceProbeAllows([&] { EncodeFunctionNode(name, args, out_ir); });
}

bool TryEncodeLanceExprIRLike(bool case_insensitive, bool has_escape, uint8_t escape_char,
                              const string& expr, const string& pattern, string& out_ir) {
  return LanceProbeAllows(
      [&] { EncodeLikeNode(case_insensitive, has_escape, escape_char, expr, pattern, out_ir); });
}

bool TryEncodeLanceExprIRRegexp(uint8_t mode, bool has_flags, const string& expr,
                                const string& pattern, const string& flags, string& out_ir) {
  return LanceProbeAllows([&] { EncodeRegexpNode(mode, has_flags, expr, pattern, flags, out_ir); });
}

void EncodeLanceExprIR(const LogicalGet& scan_get, const LanceScanBindData& scan_bind,
                       const LogicalOperator& expression_scope, const Expression& expr,
                       string& out_ir) {
  string root;
  EncodeUpdateExprNode(scan_get, scan_bind, expression_scope, expr, 0, root);
  out_ir = EncodeMessage(root);
}

LogicalOperator& LanceSingleChildOperator(LogicalOperator& op, const char* missing_message) {
  if (op.children.empty() || !op.children[0]) {
    throw InternalException("%s", missing_message);
  }
  return *op.children[0];
}

const LogicalOperator& LanceSingleChildOperator(const LogicalOperator& op,
                                                const char* missing_message) {
  if (op.children.empty() || !op.children[0]) {
    throw InternalException("%s", missing_message);
  }
  return *op.children[0];
}

}
