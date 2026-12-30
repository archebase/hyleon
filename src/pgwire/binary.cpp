#include "hyleon/pgwire/binary.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/vector.hpp>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/uuid.hpp"

#include "../detail/binary_numeric.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/types.hpp"
using namespace ::hyleon::common::bytes;

namespace hyleon::pgwire {

using namespace detail;

namespace {

template <class T>
bool IsPostgresInfinity(T value) {
  return value == std::numeric_limits<T>::max() || value == std::numeric_limits<T>::min();
}

template <class T>
bool IsTemporalInfinity(T value) {
  return IsPostgresInfinity(value) || value == -std::numeric_limits<T>::max();
}

template <class T>
T PostgresInfinitySentinel(T value) {
  return value > 0 ? std::numeric_limits<T>::max() : std::numeric_limits<T>::min();
}

template <class T>
bool NarrowingFits(int64_t value) {
  if constexpr (std::is_signed_v<T>) {
    return value >= static_cast<int64_t>(std::numeric_limits<T>::min()) &&
           value <= static_cast<int64_t>(std::numeric_limits<T>::max());
  }
  return value >= 0 &&
         static_cast<uint64_t>(value) <= static_cast<uint64_t>(std::numeric_limits<T>::max());
}

template <class T>
BinaryValueStatus EncodeInteger(int64_t value, std::string& out) {
  if (!NarrowingFits<T>(value)) {
    return BinaryValueStatus::ValueOutOfRange;
  }
  if constexpr (sizeof(T) == sizeof(uint16_t)) {
    ::hyleon::common::bytes::WriteBigEndianU16(out, static_cast<uint16_t>(value));
  } else if constexpr (sizeof(T) == sizeof(uint32_t)) {
    ::hyleon::common::bytes::WriteBigEndianU32(out, static_cast<uint32_t>(value));
  } else {
    ::hyleon::common::bytes::WriteBigEndianU64(out, static_cast<uint64_t>(value));
  }
  return BinaryValueStatus::Ok;
}

template <class T>
bool OffsetFits(int64_t value, int64_t offset) {
  if (offset >= 0) {
    return value <= static_cast<int64_t>(std::numeric_limits<T>::max()) - offset;
  }
  return value >= static_cast<int64_t>(std::numeric_limits<T>::min()) - offset;
}

template <class T>
BinaryValueStatus ReadInteger(std::string_view payload, CopyValue& value, CopyValue::Kind kind,
                              int64_t epoch_offset = 0) {
  if (payload.size() != sizeof(T)) {
    return payload.size() < sizeof(T) ? BinaryValueStatus::Truncated : BinaryValueStatus::Malformed;
  }
  T encoded = 0;
  if constexpr (sizeof(T) == sizeof(uint16_t)) {
    encoded = static_cast<T>(::hyleon::common::bytes::ReadBigEndianU16(payload, 0));
  } else if constexpr (sizeof(T) == sizeof(uint32_t)) {
    encoded = static_cast<T>(::hyleon::common::bytes::ReadBigEndianU32(payload, 0));
  } else {
    encoded = static_cast<T>(::hyleon::common::bytes::ReadBigEndianU64(payload, 0));
  }
  value.kind = kind;
  value.integer = static_cast<int64_t>(encoded);
  if (IsPostgresInfinity(encoded)) {
    return BinaryValueStatus::Ok;
  }
  if (!OffsetFits<T>(value.integer, epoch_offset)) {
    return BinaryValueStatus::OutOfRange;
  }
  value.integer += epoch_offset;
  return BinaryValueStatus::Ok;
}

}

uint16_t ReadBigEndianUInt16(std::string_view bytes, size_t offset) {
  return ::hyleon::common::bytes::ReadBigEndianU16(bytes, offset);
}

uint32_t ReadBigEndianUInt32(std::string_view bytes, size_t offset) {
  return ::hyleon::common::bytes::ReadBigEndianU32(bytes, offset);
}

uint64_t ReadBigEndianUInt64(std::string_view bytes, size_t offset) {
  return ::hyleon::common::bytes::ReadBigEndianU64(bytes, offset);
}

void AppendBigEndian16(std::string& out, uint16_t value) {
  ::hyleon::common::bytes::WriteBigEndianU16(out, value);
}

void AppendBigEndian32(std::string& out, uint32_t value) {
  ::hyleon::common::bytes::WriteBigEndianU32(out, value);
}

void AppendBigEndian64(std::string& out, uint64_t value) {
  ::hyleon::common::bytes::WriteBigEndianU64(out, value);
}

bool SupportsBinaryType(uint32_t type_oid) {
  const uint32_t array_element = ArrayElementOid(type_oid);
  if (array_element != 0) {
    return SupportsBinaryType(array_element);
  }
  const PgOidType* const type = FindPgOidType(type_oid);
  return type != nullptr && type->supports_binary;
}

std::string BinaryTypeName(uint32_t type_oid) {
  if (const uint32_t element = ArrayElementOid(type_oid); element != 0) {
    return BinaryTypeName(element) + "[]";
  }
  const PgOidType* const type = FindPgOidType(type_oid);
  if (type == nullptr || type->binary_name == nullptr) {
    return std::to_string(type_oid);
  }
  return type->binary_name;
}

bool RejectUnsupportedBinaryColumn(const std::string& column, CopyError& error) {
  return RejectCopy(
      error, sqlstate::kFeatureNotSupported,
      "the binary format of column \"" + column + "\" is not supported by this server");
}

const duckdb::LogicalType& ArrayChildType(const duckdb::LogicalType& type) {
  return type.id() == duckdb::LogicalTypeId::ARRAY ? duckdb::ArrayType::GetChildType(type)
                                                   : duckdb::ListType::GetChildType(type);
}

const duckdb::LogicalType& ArrayElementType(const duckdb::LogicalType& type) {
  const duckdb::LogicalType* element = &ArrayChildType(type);
  while (element->id() == duckdb::LogicalTypeId::LIST ||
         element->id() == duckdb::LogicalTypeId::ARRAY) {
    element = &ArrayChildType(*element);
  }
  return *element;
}

bool SupportsBinaryLogicalType(const duckdb::LogicalType& type) {
  switch (type.id()) {
    case duckdb::LogicalTypeId::BOOLEAN:
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::UTINYINT:
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::USMALLINT:
    case duckdb::LogicalTypeId::BIGINT:
    case duckdb::LogicalTypeId::UINTEGER:
    case duckdb::LogicalTypeId::UBIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
    case duckdb::LogicalTypeId::UHUGEINT:
    case duckdb::LogicalTypeId::BIGNUM:
    case duckdb::LogicalTypeId::FLOAT:
    case duckdb::LogicalTypeId::DOUBLE:
    case duckdb::LogicalTypeId::VARCHAR:
    case duckdb::LogicalTypeId::STRING_LITERAL:
    case duckdb::LogicalTypeId::BLOB:
    case duckdb::LogicalTypeId::DATE:
    case duckdb::LogicalTypeId::TIME:
    case duckdb::LogicalTypeId::TIME_NS:
    case duckdb::LogicalTypeId::TIMESTAMP:
    case duckdb::LogicalTypeId::TIMESTAMP_SEC:
    case duckdb::LogicalTypeId::TIMESTAMP_MS:
    case duckdb::LogicalTypeId::TIMESTAMP_NS:
    case duckdb::LogicalTypeId::TIMESTAMP_TZ:
    case duckdb::LogicalTypeId::TIMESTAMP_TZ_NS:
    case duckdb::LogicalTypeId::DECIMAL:
    case duckdb::LogicalTypeId::UUID:
      return true;
    case duckdb::LogicalTypeId::LIST:
    case duckdb::LogicalTypeId::ARRAY:
      return SupportsBinaryLogicalType(ArrayChildType(type));
    default:
      return false;
  }
}

const duckdb::vector<duckdb::Value>& ArrayElements(const duckdb::Value& value) {
  return value.type().id() == duckdb::LogicalTypeId::ARRAY ? duckdb::ArrayValue::GetChildren(value)
                                                           : duckdb::ListValue::GetChildren(value);
}

size_t ArrayNestingDepth(const duckdb::LogicalType& type) {
  size_t depth = 0;
  const duckdb::LogicalType* level = &type;
  while (level->id() == duckdb::LogicalTypeId::LIST ||
         level->id() == duckdb::LogicalTypeId::ARRAY) {
    depth++;
    level = &ArrayChildType(*level);
  }
  return depth;
}

size_t ArrayValueDepth(const duckdb::Value& value, size_t limit) {
  const duckdb::LogicalTypeId root_id = value.type().id();
  if (root_id != duckdb::LogicalTypeId::LIST && root_id != duckdb::LogicalTypeId::ARRAY) {
    return 0;
  }
  struct Frame {
    const duckdb::Value* value;
    size_t child_index;
    size_t depth;
  };
  std::vector<Frame> stack;
  stack.push_back({&value, 0, 1});
  size_t deepest = 1;
  while (!stack.empty()) {
    Frame& frame = stack.back();
    const auto& children = ArrayElements(*frame.value);
    if (frame.child_index >= children.size()) {
      if (frame.depth > deepest) {
        deepest = frame.depth;
      }
      stack.pop_back();
      continue;
    }
    const duckdb::Value& child = children[frame.child_index++];
    if (child.IsNull()) {
      continue;
    }
    const duckdb::LogicalTypeId child_id = child.type().id();
    if (child_id != duckdb::LogicalTypeId::LIST && child_id != duckdb::LogicalTypeId::ARRAY) {
      continue;
    }
    if (frame.depth >= limit) {
      return limit;
    }
    stack.push_back({&child, 0, frame.depth + 1});
  }
  return deepest;
}

bool CollectArrayShape(const duckdb::Value& value, const duckdb::LogicalType& type, size_t level,
                       size_t depth, std::vector<int32_t>& dims) {
  const auto& children = ArrayElements(value);
  if (children.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
    return false;
  }
  const auto size = static_cast<int32_t>(children.size());
  if (level == dims.size()) {
    dims.push_back(size);
  } else if (dims[level] != size) {
    return false;
  }
  if (type.id() == duckdb::LogicalTypeId::ARRAY &&
      children.size() != duckdb::ArrayType::GetSize(type)) {
    return false;
  }
  const duckdb::LogicalType& child_type = ArrayChildType(type);
  const bool innermost = level + 1 >= depth;
  for (const duckdb::Value& child : children) {
    const duckdb::LogicalTypeId child_id = child.type().id();
    const bool child_is_array =
        child_id == duckdb::LogicalTypeId::LIST || child_id == duckdb::LogicalTypeId::ARRAY;
    if (innermost) {
      if (child_is_array && !child.IsNull()) {
        return false;
      }
      continue;
    }
    if (!child_is_array || child.IsNull()) {
      return false;
    }
    if (!CollectArrayShape(child, child_type, level + 1, depth, dims)) {
      return false;
    }
  }
  return true;
}

BinaryValueStatus AppendArrayElement(std::string& out, const duckdb::Value& element,
                                     const duckdb::LogicalType& element_type, bool& has_null) {
  if (element.IsNull()) {
    has_null = true;
    AppendBigEndian32(out, 0xFFFFFFFFU);
    return BinaryValueStatus::Ok;
  }
  std::string encoded;
  const BinaryValueStatus status = EncodeBinaryValue(element, element_type, encoded);
  if (status != BinaryValueStatus::Ok) {
    return status;
  }
  std::string error;
  if (!CheckWireLength(encoded.size(), "array element length", error)) {
    return BinaryValueStatus::OutOfRange;
  }
  AppendBigEndian32(out, static_cast<uint32_t>(encoded.size()));
  out += encoded;
  return BinaryValueStatus::Ok;
}

BinaryValueStatus AppendArrayDimension(std::string& out, const duckdb::Value& value,
                                       const duckdb::LogicalType& type, size_t level,
                                       const std::vector<int32_t>& dims, bool& has_null) {
  const auto& children = ArrayElements(value);
  const duckdb::LogicalType& child_type = ArrayChildType(type);
  const bool innermost = level + 1 >= dims.size();
  for (const duckdb::Value& child : children) {
    if (innermost) {
      const BinaryValueStatus status = AppendArrayElement(out, child, child_type, has_null);
      if (status != BinaryValueStatus::Ok) {
        return status;
      }
      continue;
    }
    if (child.IsNull()) {
      return BinaryValueStatus::Malformed;
    }
    const BinaryValueStatus status =
        AppendArrayDimension(out, child, child_type, level + 1, dims, has_null);
    if (status != BinaryValueStatus::Ok) {
      return status;
    }
  }
  return BinaryValueStatus::Ok;
}

BinaryValueStatus EncodeBinaryArray(const duckdb::Value& value, const duckdb::LogicalType& type,
                                    std::string& out) {
  const duckdb::LogicalTypeId id = value.type().id();
  if (value.IsNull() || (id != duckdb::LogicalTypeId::LIST && id != duckdb::LogicalTypeId::ARRAY)) {
    return BinaryValueStatus::Malformed;
  }
  const uint32_t array_oid = ArrayOidFor(MapLogicalType(ArrayElementType(type)).oid);
  if (array_oid == 0) {
    return BinaryValueStatus::UnsupportedType;
  }
  const size_t max_depth = static_cast<size_t>(kMaxArrayDimensions) + 1;
  const size_t depth = ArrayValueDepth(value, max_depth);
  if (depth >= max_depth) {
    return BinaryValueStatus::TooDeep;
  }
  if (depth > ArrayNestingDepth(type)) {
    return BinaryValueStatus::Malformed;
  }
  const auto depth_status = CheckArrayDepth(static_cast<int64_t>(depth));
  if (depth_status != BinaryValueStatus::Ok) {
    return depth_status;
  }
  std::vector<int32_t> dims;
  if (!CollectArrayShape(value, type, 0, depth, dims)) {
    return BinaryValueStatus::Malformed;
  }
  const auto dims_status = CheckArrayDimensions(static_cast<int64_t>(dims.size()));
  if (dims_status != BinaryValueStatus::Ok) {
    return dims_status;
  }
  std::string elements;
  bool has_null = false;
  const BinaryValueStatus status = AppendArrayDimension(elements, value, type, 0, dims, has_null);
  if (status != BinaryValueStatus::Ok) {
    return status;
  }
  out.clear();
  AppendBigEndian32(out, static_cast<uint32_t>(dims.size()));
  AppendBigEndian32(out, has_null ? 1U : 0U);
  AppendBigEndian32(out, ArrayElementOid(array_oid));
  for (const int32_t size : dims) {
    AppendBigEndian32(out, static_cast<uint32_t>(size));
    AppendBigEndian32(out, 1);
  }
  out += elements;
  return BinaryValueStatus::Ok;
}

BinaryValueStatus EncodePostgresDays(int32_t days, std::string& out) {
  if (IsTemporalInfinity(days)) {
    out.reserve(4);
    AppendBigEndian32(out, static_cast<uint32_t>(PostgresInfinitySentinel(days)));
    return BinaryValueStatus::Ok;
  }
  if (!OffsetFits<int32_t>(days, -kPostgresEpochDays)) {
    return BinaryValueStatus::Malformed;
  }
  out.reserve(4);
  AppendBigEndian32(out, static_cast<uint32_t>(days - kPostgresEpochDays));
  return BinaryValueStatus::Ok;
}

BinaryValueStatus EncodePostgresMicros(int64_t micros, std::string& out) {
  if (IsTemporalInfinity(micros)) {
    out.reserve(8);
    AppendBigEndian64(out, static_cast<uint64_t>(PostgresInfinitySentinel(micros)));
    return BinaryValueStatus::Ok;
  }
  if (!OffsetFits<int64_t>(micros, -kPostgresEpochMicros)) {
    return BinaryValueStatus::Malformed;
  }
  out.reserve(8);
  AppendBigEndian64(out, static_cast<uint64_t>(micros - kPostgresEpochMicros));
  return BinaryValueStatus::Ok;
}

BinaryValueStatus EncodeBinaryValue(const duckdb::Value& value, const duckdb::LogicalType& type,
                                    std::string& out) {
  out.clear();
  if (type.IsJSONType()) {
    out.push_back('\x01');
    out += value.ToString();
    return BinaryValueStatus::Ok;
  }
  switch (type.id()) {
    case duckdb::LogicalTypeId::BOOLEAN:
      out.push_back(value.GetValue<bool>() ? '\x01' : '\x00');
      return BinaryValueStatus::Ok;
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
      return EncodeInteger<int16_t>(value.GetValue<int16_t>(), out);
    case duckdb::LogicalTypeId::UTINYINT:
      return EncodeInteger<uint16_t>(static_cast<int64_t>(value.GetValue<uint8_t>()), out);
    case duckdb::LogicalTypeId::INTEGER:
      return EncodeInteger<int32_t>(value.GetValue<int32_t>(), out);
    case duckdb::LogicalTypeId::USMALLINT:
      return EncodeInteger<uint32_t>(static_cast<int64_t>(value.GetValue<uint16_t>()), out);
    case duckdb::LogicalTypeId::BIGINT:
      return EncodeInteger<int64_t>(value.GetValue<int64_t>(), out);
    case duckdb::LogicalTypeId::UINTEGER:
      return EncodeInteger<uint64_t>(static_cast<int64_t>(value.GetValue<uint32_t>()), out);
    case duckdb::LogicalTypeId::UBIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
    case duckdb::LogicalTypeId::UHUGEINT:
    case duckdb::LogicalTypeId::BIGNUM:
    case duckdb::LogicalTypeId::DECIMAL:
      return AppendNumeric(out, value.ToString());
    case duckdb::LogicalTypeId::FLOAT: {
      const float number = value.GetValue<float>();
      uint32_t bits = 0;
      std::memcpy(&bits, &number, sizeof(bits));
      AppendBigEndian32(out, bits);
      return BinaryValueStatus::Ok;
    }
    case duckdb::LogicalTypeId::DOUBLE: {
      const double number = value.GetValue<double>();
      uint64_t bits = 0;
      std::memcpy(&bits, &number, sizeof(bits));
      AppendBigEndian64(out, bits);
      return BinaryValueStatus::Ok;
    }
    case duckdb::LogicalTypeId::VARCHAR:
    case duckdb::LogicalTypeId::STRING_LITERAL:
    case duckdb::LogicalTypeId::BLOB:
      out.assign(duckdb::StringValue::Get(value));
      return BinaryValueStatus::Ok;
    case duckdb::LogicalTypeId::DATE:
      return EncodePostgresDays(value.GetValue<duckdb::date_t>().days, out);
    case duckdb::LogicalTypeId::TIME_NS: {
      const int64_t micros = value.GetValue<duckdb::dtime_t>().value;
      const BinaryValueStatus status = CheckTimeMicros(micros);
      if (status != BinaryValueStatus::Ok) {
        return status;
      }
      return EncodeInteger<int64_t>(micros, out);
    }
    case duckdb::LogicalTypeId::TIME: {
      const int64_t micros = value.GetValue<duckdb::dtime_t>().value;
      const BinaryValueStatus status = CheckTimeMicros(micros);
      if (status != BinaryValueStatus::Ok) {
        return status;
      }
      out.reserve(8);
      AppendBigEndian64(out, static_cast<uint64_t>(micros));
      return BinaryValueStatus::Ok;
    }
    case duckdb::LogicalTypeId::TIMESTAMP:
    case duckdb::LogicalTypeId::TIMESTAMP_SEC:
    case duckdb::LogicalTypeId::TIMESTAMP_MS:
    case duckdb::LogicalTypeId::TIMESTAMP_NS:
      return EncodePostgresMicros(value.GetValue<duckdb::timestamp_t>().value, out);
    case duckdb::LogicalTypeId::TIMESTAMP_TZ:
      return EncodePostgresMicros(value.GetValue<duckdb::timestamp_tz_t>().value, out);
    case duckdb::LogicalTypeId::TIMESTAMP_TZ_NS:
      return EncodePostgresMicros(
          duckdb::Cast::Operation<duckdb::timestamp_tz_ns_t, duckdb::timestamp_t>(
              value.GetValue<duckdb::timestamp_tz_ns_t>())
              .value,
          out);
    case duckdb::LogicalTypeId::UUID: {
      std::string bytes;
      if (!UuidBytes(value.ToString(), bytes)) {
        return BinaryValueStatus::Malformed;
      }
      out = std::move(bytes);
      return BinaryValueStatus::Ok;
    }
    case duckdb::LogicalTypeId::LIST:
    case duckdb::LogicalTypeId::ARRAY:
      return EncodeBinaryArray(value, type, out);
    default:
      return BinaryValueStatus::UnsupportedType;
  }
}

BinaryValueStatus DecodeBinaryArray(uint32_t array_oid, std::string_view payload,
                                    CopyValue& value) {
  if (payload.size() < 12) {
    return BinaryValueStatus::Truncated;
  }
  const auto dimensions = static_cast<int64_t>(ReadBigEndianUInt32(payload, 0));
  const uint32_t flags = ReadBigEndianUInt32(payload, 4);
  const uint32_t element_oid = ReadBigEndianUInt32(payload, 8);
  const auto dimensions_status = CheckArrayDimensions(dimensions);
  if (dimensions_status != BinaryValueStatus::Ok) {
    return dimensions_status;
  }
  const uint32_t declared_element_oid = ArrayElementOid(array_oid);
  if (!SupportsBinaryType(declared_element_oid)) {
    return BinaryValueStatus::UnsupportedType;
  }
  if (element_oid != declared_element_oid) {
    return BinaryValueStatus::Malformed;
  }
  if (flags > 1) {
    return BinaryValueStatus::Malformed;
  }
  const auto dimension_count = static_cast<size_t>(dimensions);
  const size_t max_elements = payload.size() / 4;
  if (dimension_count > (payload.size() - 12) / 8) {
    return BinaryValueStatus::Truncated;
  }
  size_t offset = 12;
  size_t total = dimensions == 0 ? 0 : 1;
  std::vector<int32_t> sizes;
  sizes.reserve(dimension_count);
  for (int64_t dimension = 0; dimension < dimensions; dimension++) {
    if (offset + 8 > payload.size()) {
      return BinaryValueStatus::Truncated;
    }
    const auto size = static_cast<int32_t>(ReadBigEndianUInt32(payload, offset));
    const auto lower_bound = static_cast<int32_t>(ReadBigEndianUInt32(payload, offset + 4));
    offset += 8;
    if (size < 0 || lower_bound != 1) {
      return BinaryValueStatus::Malformed;
    }
    sizes.push_back(size);
    const auto elements = static_cast<size_t>(size);
    if (elements != 0 && total > max_elements / elements) {
      return BinaryValueStatus::Truncated;
    }
    total *= elements;
  }
  if (total > max_elements) {
    return BinaryValueStatus::Truncated;
  }
  if (total > kMaxDecodedArrayElements) {
    return BinaryValueStatus::Malformed;
  }
  value.kind = CopyValue::Kind::Array;
  value.element_oid = declared_element_oid;
  value.dimensions = std::move(sizes);
  value.elements.clear();
  value.elements.reserve(total);
  for (size_t index = 0; index < total; index++) {
    if (offset + 4 > payload.size()) {
      return BinaryValueStatus::Truncated;
    }
    const auto length = static_cast<int32_t>(ReadBigEndianUInt32(payload, offset));
    offset += 4;
    if (length < 0) {
      value.elements.emplace_back();
      continue;
    }
    if (offset + static_cast<size_t>(length) > payload.size()) {
      return BinaryValueStatus::Truncated;
    }
    CopyValue element;
    const BinaryValueStatus status = DecodeBinaryValue(
        declared_element_oid, payload.substr(offset, static_cast<size_t>(length)), element);
    if (status != BinaryValueStatus::Ok) {
      return status;
    }
    value.elements.push_back(std::move(element));
    offset += static_cast<size_t>(length);
  }
  return BinaryValueStatus::Ok;
}

BinaryValueStatus DecodeBinaryValue(uint32_t type_oid, std::string_view payload, CopyValue& value) {
  if (ArrayElementOid(type_oid) != 0) {
    return DecodeBinaryArray(type_oid, payload, value);
  }
  const auto wrong_size = [&](size_t expected) {
    return payload.size() < expected ? BinaryValueStatus::Truncated : BinaryValueStatus::Malformed;
  };
  switch (type_oid) {
    case pg_oid::kBool:
      if (payload.size() != 1) {
        return wrong_size(1);
      }
      value.kind = CopyValue::Kind::Bool;
      value.boolean = payload[0] != 0;
      return BinaryValueStatus::Ok;
    case pg_oid::kInt2:
      return ReadInteger<int16_t>(payload, value, CopyValue::Kind::Integer);
    case pg_oid::kInt4:
      return ReadInteger<int32_t>(payload, value, CopyValue::Kind::Integer);
    case pg_oid::kInt8:
      return ReadInteger<int64_t>(payload, value, CopyValue::Kind::Integer);
    case pg_oid::kFloat4: {
      if (payload.size() != 4) {
        return wrong_size(4);
      }
      const uint32_t bits = ReadBigEndianUInt32(payload, 0);
      float decoded = 0;
      std::memcpy(&decoded, &bits, sizeof(decoded));
      value.kind = CopyValue::Kind::Real;
      value.real = decoded;
      return BinaryValueStatus::Ok;
    }
    case pg_oid::kFloat8: {
      if (payload.size() != 8) {
        return wrong_size(8);
      }
      const uint64_t bits = ReadBigEndianUInt64(payload, 0);
      double decoded = 0;
      std::memcpy(&decoded, &bits, sizeof(decoded));
      value.kind = CopyValue::Kind::Real;
      value.real = decoded;
      return BinaryValueStatus::Ok;
    }
    case pg_oid::kBytea:
      value.kind = CopyValue::Kind::Blob;
      value.bytes.assign(payload);
      return BinaryValueStatus::Ok;
    case pg_oid::kText:
    case pg_oid::kVarchar:
    case pg_oid::kBpchar:
    case pg_oid::kName:
    case pg_oid::kJson:
      value.kind = CopyValue::Kind::Text;
      value.bytes.assign(payload);
      return BinaryValueStatus::Ok;
    case pg_oid::kJsonb:
      if (payload.empty() || payload[0] != '\x01') {
        return BinaryValueStatus::Malformed;
      }
      value.kind = CopyValue::Kind::Text;
      value.bytes.assign(payload.substr(1));
      return BinaryValueStatus::Ok;
    case pg_oid::kDate:
      return ReadInteger<int32_t>(payload, value, CopyValue::Kind::Date, kPostgresEpochDays);
    case pg_oid::kTime: {
      const BinaryValueStatus status = ReadInteger<int64_t>(payload, value, CopyValue::Kind::Time);
      if (status != BinaryValueStatus::Ok || IsPostgresInfinity(value.integer)) {
        return status;
      }
      return CheckTimeMicros(value.integer);
    }
    case pg_oid::kTimestamp:
      return ReadInteger<int64_t>(payload, value, CopyValue::Kind::Timestamp, kPostgresEpochMicros);
    case pg_oid::kTimestamptz:
      return ReadInteger<int64_t>(payload, value, CopyValue::Kind::TimestampTz,
                                  kPostgresEpochMicros);
    case pg_oid::kUuid:
      if (payload.size() != 16) {
        return wrong_size(16);
      }
      value.kind = CopyValue::Kind::Text;
      value.bytes = duckdb::BaseUUID::ToString(
          duckdb::BaseUUID::FromBlob(duckdb::const_data_ptr_cast(payload.data())));
      return BinaryValueStatus::Ok;
    case pg_oid::kNumeric: {
      std::string rendered;
      const BinaryValueStatus status = DecodeNumeric(payload, rendered);
      if (status != BinaryValueStatus::Ok) {
        return status;
      }
      value.kind = CopyValue::Kind::Text;
      value.bytes = std::move(rendered);
      return BinaryValueStatus::Ok;
    }
    default:
      return BinaryValueStatus::UnsupportedType;
  }
}

namespace {

duckdb::Value AbsentValue(const duckdb::LogicalType& declared) {
  return declared.id() == duckdb::LogicalTypeId::INVALID ? duckdb::Value()
                                                         : duckdb::Value(declared);
}

bool IsArrayType(const duckdb::LogicalType& type) {
  return type.id() == duckdb::LogicalTypeId::LIST || type.id() == duckdb::LogicalTypeId::ARRAY;
}

}

duckdb::Value CopyValueToValue(const CopyValue& value) {
  return CopyValueToValue(value, duckdb::LogicalType());
}

duckdb::Value CopyValueToValue(const CopyValue& value, const duckdb::LogicalType& declared) {
  switch (value.kind) {
    case CopyValue::Kind::Null:
      return AbsentValue(declared);
    case CopyValue::Kind::Bool:
      return duckdb::Value::BOOLEAN(value.boolean);
    case CopyValue::Kind::Integer:
      return duckdb::Value::BIGINT(value.integer);
    case CopyValue::Kind::Real:
      return duckdb::Value::DOUBLE(value.real);
    case CopyValue::Kind::Text:
      return {value.bytes};
    case CopyValue::Kind::Blob:
      return duckdb::Value::BLOB(duckdb::const_data_ptr_cast(value.bytes.data()),
                                 value.bytes.size());
    case CopyValue::Kind::Date:
      return duckdb::Value::DATE(duckdb::date_t(static_cast<int32_t>(value.integer)));
    case CopyValue::Kind::Time:
      return duckdb::Value::TIME(duckdb::dtime_t(value.integer));
    case CopyValue::Kind::Timestamp:
      return duckdb::Value::TIMESTAMP(duckdb::timestamp_t(value.integer));
    case CopyValue::Kind::TimestampTz:
      return duckdb::Value::TIMESTAMPTZ(duckdb::timestamp_tz_t(value.integer));
    case CopyValue::Kind::Array: {
      duckdb::LogicalType child_type =
          IsArrayType(declared) ? ArrayElementType(declared) : duckdb::LogicalType();
      std::vector<duckdb::Value> level;
      level.reserve(value.elements.size());
      for (const CopyValue& element : value.elements) {
        level.push_back(CopyValueToValue(element, child_type));
      }
      for (size_t dimension = value.dimensions.size(); dimension > 1; dimension--) {
        const auto stride = static_cast<size_t>(value.dimensions[dimension - 1]);
        if (stride == 0 || level.empty()) {
          level.clear();
          break;
        }
        if (child_type.id() == duckdb::LogicalTypeId::INVALID) {
          child_type = level.front().type();
        }
        std::vector<duckdb::Value> grouped;
        grouped.reserve(level.size() / stride);
        for (size_t at = 0; at + stride <= level.size(); at += stride) {
          std::vector<duckdb::Value> slice(
              level.begin() + static_cast<std::ptrdiff_t>(at),
              level.begin() + static_cast<std::ptrdiff_t>(at + stride));
          grouped.push_back(duckdb::Value::LIST(child_type, std::move(slice)));
        }
        level = std::move(grouped);
      }
      if (child_type.id() == duckdb::LogicalTypeId::INVALID) {
        child_type = level.empty() ? duckdb::LogicalType::SQLNULL : level.front().type();
      }
      return duckdb::Value::LIST(child_type, std::move(level));
    }
  }
  return duckdb::Value();
}

}
