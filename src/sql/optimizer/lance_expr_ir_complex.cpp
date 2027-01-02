#include "hyleon/sql/optimizer/lance_expr_ir_complex.hpp"

#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/sql/optimizer/lance_expr_ir.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/timestamp.hpp"

#include <cstdint>
#include <limits>
#include <utility>

using namespace ::hyleon::common;
using namespace ::duckdb;

namespace hyleon::sql {

namespace {

enum class LanceUpdateExprIRLiteralTag : uint8_t {
  NullValue = 0,
  BOOL = 1,
  I64 = 2,
  U64 = 3,
  F32 = 4,
  F64 = 5,
  STRING = 6,
  DATE32 = 7,
  TIMESTAMP = 8,
  DECIMAL128 = 9,
  ListValue = 10,
  ArrayValue = 11,
  StructValue = 12,
  MapValue = 13,
};

enum class LanceUpdateExprIRTimestampUnit : uint8_t {
  SECOND = 0,
  MILLISECOND = 1,
  MICROSECOND = 2,
  NANOSECOND = 3,
};

enum class LanceUpdateExprIRTypeTag : uint8_t {
  BOOL = 1,
  INT8 = 2,
  INT16 = 3,
  INT32 = 4,
  INT64 = 5,
  UINT8 = 6,
  UINT16 = 7,
  UINT32 = 8,
  UINT64 = 9,
  FLOAT32 = 10,
  FLOAT64 = 11,
  VARCHAR = 12,
  DATE32 = 13,
  TIMESTAMP = 14,
  DECIMAL128 = 15,
  LIST = 16,
  ARRAY = 17,
  STRUCT = 18,
  MAP = 19,
};

LanceUpdateExprIRTimestampUnit MapTimestampUnit(LogicalTypeId type_id) {
  switch (type_id) {
    case LogicalTypeId::TIMESTAMP_SEC:
      return LanceUpdateExprIRTimestampUnit::SECOND;
    case LogicalTypeId::TIMESTAMP_MS:
      return LanceUpdateExprIRTimestampUnit::MILLISECOND;
    case LogicalTypeId::TIMESTAMP_NS:
      return LanceUpdateExprIRTimestampUnit::NANOSECOND;
    default:
      return LanceUpdateExprIRTimestampUnit::MICROSECOND;
  }
}

void EncodeDecimalTypeHint(const LogicalType& type, string& out) {
  auto precision = DecimalType::GetWidth(type);
  auto scale_u8 = DecimalType::GetScale(type);
  if (scale_u8 > static_cast<uint8_t>(std::numeric_limits<int8_t>::max())) {
    throw NotImplementedException("Lance UPDATE does not support DECIMAL scale > 127");
  }
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::DECIMAL128));
  WriteU8(out, precision);
  WriteU8(out, scale_u8);
}

void EncodeTypeHintBody(const LogicalType& type, int64_t depth, string& out) {
  LanceCheckExprIRNestingDepth(depth, "SET");
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::BOOL));
      return;
    case LogicalTypeId::TINYINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::INT8));
      return;
    case LogicalTypeId::SMALLINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::INT16));
      return;
    case LogicalTypeId::INTEGER:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::INT32));
      return;
    case LogicalTypeId::BIGINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::INT64));
      return;
    case LogicalTypeId::UTINYINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::UINT8));
      return;
    case LogicalTypeId::USMALLINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::UINT16));
      return;
    case LogicalTypeId::UINTEGER:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::UINT32));
      return;
    case LogicalTypeId::UBIGINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::UINT64));
      return;
    case LogicalTypeId::FLOAT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::FLOAT32));
      return;
    case LogicalTypeId::DOUBLE:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::FLOAT64));
      return;
    case LogicalTypeId::VARCHAR:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::VARCHAR));
      return;
    case LogicalTypeId::DATE:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::DATE32));
      return;
    case LogicalTypeId::TIMESTAMP:
    case LogicalTypeId::TIMESTAMP_SEC:
    case LogicalTypeId::TIMESTAMP_MS:
    case LogicalTypeId::TIMESTAMP_NS:
    case LogicalTypeId::TIMESTAMP_TZ: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::TIMESTAMP));
      WriteU8(out, static_cast<uint8_t>(MapTimestampUnit(type.id())));
      return;
    }
    case LogicalTypeId::DECIMAL: {
      EncodeDecimalTypeHint(type, out);
      return;
    }
    case LogicalTypeId::LIST: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::LIST));
      EncodeTypeHintBody(ListType::GetChildType(type), depth + 1, out);
      return;
    }
    case LogicalTypeId::ARRAY: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::ARRAY));
      EncodeTypeHintBody(ArrayType::GetChildType(type), depth + 1, out);
      const auto size = ArrayType::GetSize(type);
      if (size > static_cast<idx_t>(kLanceExprIrMaxArraySize)) {
        throw NotImplementedException("Lance UPDATE does not support ARRAY size > %u",
                                      kLanceExprIrMaxArraySize);
      }
      WriteU32(out, static_cast<uint32_t>(size));
      return;
    }
    case LogicalTypeId::STRUCT: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::STRUCT));
      const auto& children = StructType::GetChildTypes(type);
      WriteU32Count(out, children.size(), "UpdateExprIR struct type fields");
      for (const auto& child : children) {
        WriteLenPrefixedBytes(out, child.first.GetIdentifierName());
        EncodeTypeHintBody(child.second, depth + 1, out);
      }
      return;
    }
    case LogicalTypeId::MAP: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTypeTag::MAP));
      EncodeTypeHintBody(MapType::KeyType(type), depth + 1, out);
      EncodeTypeHintBody(MapType::ValueType(type), depth + 1, out);
      return;
    }
    default:
      throw NotImplementedException(
          "Lance UPDATE does not support cast target type %s in SET expressions", type.ToString());
  }
}

void EncodeDecimalLiteralBody(const Value& value, string& out) {
  auto precision = DecimalType::GetWidth(value.type());
  auto scale = DecimalType::GetScale(value.type());
  if (scale > static_cast<uint8_t>(std::numeric_limits<int8_t>::max())) {
    throw NotImplementedException("Lance UPDATE does not support DECIMAL scale > 127");
  }
  hugeint_t dec{};
  switch (value.type().InternalType()) {
    case PhysicalType::INT16:
      dec = Hugeint::Convert(value.GetValueUnsafe<int16_t>());
      break;
    case PhysicalType::INT32:
      dec = Hugeint::Convert(value.GetValueUnsafe<int32_t>());
      break;
    case PhysicalType::INT64:
      dec = Hugeint::Convert(value.GetValueUnsafe<int64_t>());
      break;
    case PhysicalType::INT128:
      dec = value.GetValueUnsafe<hugeint_t>();
      break;
    default:
      throw NotImplementedException("Lance UPDATE does not support DECIMAL literal width");
  }
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::DECIMAL128));
  WriteU8(out, precision);
  WriteU8(out, scale);
  WriteI128(out, dec);
}

bool EncodeScalarLiteralBody(const Value& value, string& out) {
  switch (value.type().id()) {
    case LogicalTypeId::BOOLEAN:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::BOOL));
      WriteU8(out, value.GetValue<bool>() ? 1 : 0);
      return true;
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::BIGINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::I64));
      WriteI64(out, value.GetValue<int64_t>());
      return true;
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::UBIGINT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::U64));
      WriteU64(out, value.GetValue<uint64_t>());
      return true;
    case LogicalTypeId::FLOAT:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::F32));
      WriteF32(out, value.GetValue<float>());
      return true;
    case LogicalTypeId::DOUBLE:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::F64));
      WriteF64(out, value.GetValue<double>());
      return true;
    case LogicalTypeId::VARCHAR:
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::STRING));
      WriteLenPrefixedBytes(out, value.GetValue<string>());
      return true;
    case LogicalTypeId::DECIMAL:
      EncodeDecimalLiteralBody(value, out);
      return true;
    case LogicalTypeId::DATE: {
      auto d = value.GetValue<date_t>();
      if (!d.IsFinite()) {
        throw NotImplementedException("Lance UPDATE does not support infinite DATE literals");
      }
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::DATE32));
      WriteI32(out, d.days);
      return true;
    }
    case LogicalTypeId::TIMESTAMP:
    case LogicalTypeId::TIMESTAMP_SEC:
    case LogicalTypeId::TIMESTAMP_MS:
    case LogicalTypeId::TIMESTAMP_NS:
    case LogicalTypeId::TIMESTAMP_TZ: {
      auto v = value.GetValue<int64_t>();
      if (!timestamp_t(v).IsFinite()) {
        throw NotImplementedException("Lance UPDATE does not support infinite TIMESTAMP literals");
      }
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::TIMESTAMP));
      WriteU8(out, static_cast<uint8_t>(MapTimestampUnit(value.type().id())));
      WriteI64(out, v);
      return true;
    }
    default:
      return false;
  }
}

void EncodeLiteralBody(const Value& value, int64_t depth, string& out) {
  LanceCheckExprIRNestingDepth(depth, "SET");
  if (value.IsNull()) {
    WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::NullValue));
    return;
  }
  if (EncodeScalarLiteralBody(value, out)) {
    return;
  }
  switch (value.type().id()) {
    case LogicalTypeId::LIST: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::ListValue));
      string type_ir;
      lance_expr_ir::EncodeTypeHint(value.type(), 0, type_ir);
      out.append(type_ir);
      const auto& children = ListValue::GetChildren(value);
      WriteU32Count(out, children.size(), "UpdateExprIR list literal elements");
      for (const auto& child : children) {
        EncodeLiteralBody(child, depth + 1, out);
      }
      return;
    }
    case LogicalTypeId::ARRAY: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::ArrayValue));
      string type_ir;
      lance_expr_ir::EncodeTypeHint(value.type(), 0, type_ir);
      out.append(type_ir);
      const auto& children = ArrayValue::GetChildren(value);
      if (children.size() != ArrayType::GetSize(value.type())) {
        throw InternalException("Lance UPDATE array literal size does not match its type");
      }
      WriteU32Count(out, children.size(), "UpdateExprIR array literal elements");
      for (const auto& child : children) {
        EncodeLiteralBody(child, depth + 1, out);
      }
      return;
    }
    case LogicalTypeId::STRUCT: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::StructValue));
      string type_ir;
      lance_expr_ir::EncodeTypeHint(value.type(), 0, type_ir);
      out.append(type_ir);
      const auto& children = StructValue::GetChildren(value);
      if (children.size() != StructType::GetChildCount(value.type())) {
        throw InternalException("Lance UPDATE struct literal size does not match its type");
      }
      WriteU32Count(out, children.size(), "UpdateExprIR struct literal fields");
      for (const auto& child : children) {
        EncodeLiteralBody(child, depth + 1, out);
      }
      return;
    }
    case LogicalTypeId::MAP: {
      WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRLiteralTag::MapValue));
      string type_ir;
      lance_expr_ir::EncodeTypeHint(value.type(), 0, type_ir);
      out.append(type_ir);
      const auto& entries = MapValue::GetChildren(value);
      WriteU32Count(out, entries.size(), "UpdateExprIR map literal entries");
      for (const auto& entry : entries) {
        if (entry.IsNull() || entry.type().id() != LogicalTypeId::STRUCT) {
          throw InternalException("Lance UPDATE map literal entry is malformed");
        }
        const auto& pair = StructValue::GetChildren(entry);
        if (pair.size() != 2) {
          throw InternalException("Lance UPDATE map literal entry is malformed");
        }
        EncodeLiteralBody(pair[0], depth + 1, out);
        EncodeLiteralBody(pair[1], depth + 1, out);
      }
      return;
    }
    default:
      throw NotImplementedException(
          "Lance UPDATE does not support literal type "
          "%s in SET expressions",
          value.type().ToString());
  }
}

}  // namespace

namespace lance_expr_ir {

void EncodeTypeHint(const LogicalType& type, int64_t depth, string& out) {
  out.clear();
  EncodeTypeHintBody(type, depth, out);
}

void EncodeLiteral(const Value& value, int64_t depth, string& out) {
  out.clear();
  WriteU8(out, static_cast<uint8_t>(LanceUpdateExprIRTag::LITERAL));
  EncodeLiteralBody(value, depth, out);
}

}  // namespace lance_expr_ir

}  // namespace hyleon::sql
