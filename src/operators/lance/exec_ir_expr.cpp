#include "duckdb/hyleon/operators/lance/exec_ir.hpp"

#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/text/ascii_case.hpp"

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <cstdint>
#include <cstring>
#include "detail/exec_ir_internal.hpp"

namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::operators::lance {

enum class ExecIrExprTag : uint8_t {
  ColumnRef = 1,
  LITERAL = 2,
  BINARY = 3,
  CAST = 4,
};

enum class ExecIrLiteralTag : uint8_t {
  Null = 0,
  INT64 = 1,
  DOUBLE = 2,
  BOOL = 3,
  STRING = 4,
  DECIMAL128 = 5,
};

enum class ExecIrOutputTypeTag : uint8_t {
  BOOL = 1,
  INT64 = 2,
  DOUBLE = 3,
  DATE = 4,
  TimestampUs = 5,
  VARCHAR = 6,
  DECIMAL = 7,
};

bool TryEncodeOutputTypeHint(const LogicalType& type, string& out) {
  out.clear();
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::BOOL));
      return true;
    case LogicalTypeId::BIGINT:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::INT64));
      return true;
    case LogicalTypeId::DOUBLE:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::DOUBLE));
      return true;
    case LogicalTypeId::DATE:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::DATE));
      return true;
    case LogicalTypeId::TIMESTAMP:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::TimestampUs));
      return true;
    case LogicalTypeId::VARCHAR:
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::VARCHAR));
      return true;
    case LogicalTypeId::DECIMAL: {
      WriteU8(out, static_cast<uint8_t>(ExecIrOutputTypeTag::DECIMAL));
      WriteU8(out, DecimalType::GetWidth(type));
      WriteU8(out, DecimalType::GetScale(type));
      return true;
    }
    default:
      return false;
  }
}

bool TryMapAggName(const Identifier& raw_name, const vector<unique_ptr<Expression>>& children,
                   bool aggregate, ExecIrAggFunc& out) {
  auto name = ::hyleon::common::text::FoldAscii(raw_name.GetIdentifierName());
  if (name == "sum") {
    out = ExecIrAggFunc::SUM;
    return true;
  }
  if (aggregate && name == "count_star") {
    out = ExecIrAggFunc::CountStar;
    return true;
  }
  if (name == "count") {
    out = children.empty() ? ExecIrAggFunc::CountStar : ExecIrAggFunc::COUNT;
    return true;
  }
  if (name == "min") {
    out = ExecIrAggFunc::MIN;
    return true;
  }
  if (name == "max") {
    out = ExecIrAggFunc::MAX;
    return true;
  }
  if (name == "avg" || name == "average") {
    out = ExecIrAggFunc::AVG;
    return true;
  }
  return false;
}

bool TryEncodeLiteral(const Value& v, string& out) {
  WriteU8(out, static_cast<uint8_t>(ExecIrExprTag::LITERAL));
  if (v.IsNull()) {
    WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::Null));
    return true;
  }
  switch (v.type().id()) {
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UTINYINT: {
      auto i64 = v.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::INT64));
      WriteI64(out, i64);
      return true;
    }
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::FLOAT: {
      auto f64 = v.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::DOUBLE));
      WriteF64(out, f64);
      return true;
    }
    case LogicalTypeId::BOOLEAN: {
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::BOOL));
      WriteU8(out, v.GetValue<bool>() ? 1 : 0);
      return true;
    }
    case LogicalTypeId::VARCHAR: {
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::STRING));
      WriteLenPrefixedBytes(out, v.GetValue<string>());
      return true;
    }
    case LogicalTypeId::DECIMAL: {
      WriteU8(out, static_cast<uint8_t>(ExecIrLiteralTag::DECIMAL128));
      WriteU8(out, DecimalType::GetWidth(v.type()));
      WriteU8(out, DecimalType::GetScale(v.type()));
      hugeint_t dec{};
      switch (v.type().InternalType()) {
        case PhysicalType::INT16:
          dec = Hugeint::Convert(v.GetValueUnsafe<int16_t>());
          break;
        case PhysicalType::INT32:
          dec = Hugeint::Convert(v.GetValueUnsafe<int32_t>());
          break;
        case PhysicalType::INT64:
          dec = Hugeint::Convert(v.GetValueUnsafe<int64_t>());
          break;
        case PhysicalType::INT128:
          dec = v.GetValueUnsafe<hugeint_t>();
          break;
        default:
          return false;
      }
      WriteI128(out, dec);
      return true;
    }
    default:
      return false;
  }
}

bool TryEncodeExecExpr(const ExecIrExprScope& scope, const Expression& expr, int64_t depth,
                       const ExecIrExprSink& sink);

bool TryEncodeBinaryExpr(const ExecIrExprScope& scope,
                         const vector<unique_ptr<Expression>>& children, const string& op_name,
                         int64_t depth, const ExecIrExprSink& sink) {
  if (children.size() != 2 || !children[0] || !children[1]) {
    return false;
  }
  uint8_t bop = 0;
  if (!TryEncodeLanceExprIRBinaryOp(op_name, bop)) {
    return false;
  }
  WriteU8(*sink.out, static_cast<uint8_t>(ExecIrExprTag::BINARY));
  WriteU8(*sink.out, bop);

  const LogicalType* decimal_type = nullptr;
  if (children[0]->GetReturnType().id() == LogicalTypeId::DECIMAL) {
    decimal_type = &children[0]->GetReturnType();
  } else if (children[1]->GetReturnType().id() == LogicalTypeId::DECIMAL) {
    decimal_type = &children[1]->GetReturnType();
  }

  for (const auto& child_expr : children) {
    if (decimal_type != nullptr &&
        child_expr->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
      Value value;
      if (!LanceTryCastConstant(child_expr->Cast<BoundConstantExpression>().GetValue(),
                                *decimal_type, value)) {
        return false;
      }
      if (!TryEncodeLiteral(value, *sink.out)) {
        return false;
      }
    } else if (!TryEncodeExecExpr(scope, *child_expr, depth + 1, sink)) {
      return false;
    }
  }
  return true;
}

bool TryEncodeExecExpr(const ExecIrExprScope& scope, const Expression& expr, int64_t depth,
                       const ExecIrExprSink& sink) {
  LanceCheckExprIRNestingDepth(depth, "exec IR");
  const auto& scan_get = *scope.scan_get;
  const auto& scan_bind = *scope.scan_bind;
  auto& out = *sink.out;
  auto& out_col_idxs = *sink.out_col_idxs;
  const auto& projection_stack = *scope.projection_stack;
  const auto* projection_exprs = scope.projection_stack_offset < projection_stack.size()
                                     ? projection_stack[scope.projection_stack_offset]
                                     : nullptr;

  auto encode_column = [&](const ColumnIndex& col_index) -> bool {
    if (col_index.IsVirtualColumn()) {
      return false;
    }
    auto col_id = col_index.GetPrimaryIndex();
    if (col_id >= scan_bind.names.size() || scan_bind.names[col_id].empty()) {
      return false;
    }
    out_col_idxs.emplace(col_id);
    WriteU8(out, static_cast<uint8_t>(ExecIrExprTag::ColumnRef));
    WriteLenPrefixedBytes(out, scan_bind.names[col_id]);
    return true;
  };

  auto cls = expr.GetExpressionClass();
  if (cls == ExpressionClass::BOUND_COLUMN_REF) {
    const auto& colref = expr.Cast<BoundColumnRefExpression>();
    if (colref.Binding().table_index != scan_get.table_index) {
      auto col_idx = colref.Binding().column_index.GetIndex();
      if (projection_exprs == nullptr || col_idx >= projection_exprs->size() ||
          !(*projection_exprs)[col_idx]) {
        return false;
      }
      return TryEncodeExecExpr(
          {&scan_get, &scan_bind, scope.projection_stack, scope.projection_stack_offset + 1},
          *(*projection_exprs)[col_idx], depth + 1, sink);
    }
    const auto& column_ids = scan_get.GetColumnIds();
    auto col_idx = colref.Binding().column_index.GetIndex();
    return col_idx < column_ids.size() && encode_column(column_ids[col_idx]);
  }
  if (cls == ExpressionClass::BOUND_REF) {
    const auto& ref = expr.Cast<BoundReferenceExpression>();
    auto ref_idx = ref.Index();
    if (projection_exprs != nullptr && ref_idx < projection_exprs->size() &&
        (*projection_exprs)[ref_idx] && (*projection_exprs)[ref_idx].get() != &expr) {
      return TryEncodeExecExpr(
          {&scan_get, &scan_bind, scope.projection_stack, scope.projection_stack_offset + 1},
          *(*projection_exprs)[ref_idx], depth + 1, sink);
    }
    const auto& column_ids = scan_get.GetColumnIds();
    return ref_idx < column_ids.size() && encode_column(column_ids[ref_idx]);
  }
  if (cls == ExpressionClass::BOUND_CONSTANT) {
    return TryEncodeLiteral(expr.Cast<BoundConstantExpression>().GetValue(), out);
  }
  if (cls == ExpressionClass::BOUND_FUNCTION) {
    const auto& fn = expr.Cast<BoundFunctionExpression>();
    if (BoundCastExpression::IsCast(expr)) {
      const auto& child = BoundCastExpression::Child(fn);
      if (child.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
        Value value;
        if (!LanceTryCastConstant(child.Cast<BoundConstantExpression>().GetValue(),
                                  fn.GetReturnType(), value)) {
          return false;
        }
        return TryEncodeLiteral(value, out);
      }
      if (BoundCastExpression::IsTryCast(fn)) {
        return false;
      }
      string type_hint;
      if (!TryEncodeOutputTypeHint(fn.GetReturnType(), type_hint)) {
        return false;
      }
      WriteU8(out, static_cast<uint8_t>(ExecIrExprTag::CAST));
      WriteBytes(out, const_data_ptr_cast(type_hint.data()), type_hint.size());
      return TryEncodeExecExpr(scope, child, depth + 1, sink);
    }
    const string op_name = fn.Function().GetName().GetIdentifierName();
    return TryEncodeBinaryExpr(scope, fn.GetChildren(), op_name, depth, sink);
  }
  if (cls == ExpressionClass::BOUND_OPERATOR) {
    const auto& op = expr.Cast<BoundOperatorExpression>();
    const string op_name = ExpressionTypeToOperator(expr.GetExpressionType());
    return TryEncodeBinaryExpr(scope, op.GetChildren(), op_name, depth, sink);
  }
  return false;
}

}  // namespace duckdb::hyleon::operators::lance
