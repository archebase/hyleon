#include "hyleon/pgwire/types.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <duckdb/common/bignum.hpp>
#include <duckdb/common/hugeint.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/types/datetime.hpp>
#include <duckdb/common/types/string_type.hpp>
#include <duckdb/common/types/timestamp_base.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/uhugeint.hpp>
#include <duckdb/common/vector/flat_vector.hpp>
#include <duckdb/main/client_context.hpp>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/bignum.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/uhugeint.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/hex.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

namespace {

struct ArrayType {
  uint32_t element_oid;
  uint32_t array_oid;
};

constexpr std::array<ArrayType, 22> kArrayTypes = {{
    {pg_oid::kBool, 1000},        {pg_oid::kBytea, 1001},    {pg_oid::kName, 1003},
    {pg_oid::kInt2, 1005},        {pg_oid::kInt4, 1007},     {pg_oid::kText, 1009},
    {pg_oid::kBpchar, 1014},      {pg_oid::kVarchar, 1015},  {pg_oid::kInt8, 1016},
    {pg_oid::kFloat4, 1021},      {pg_oid::kFloat8, 1022},   {pg_oid::kOid, 1028},
    {pg_oid::kTimestamp, 1115},   {pg_oid::kDate, 1182},     {pg_oid::kTime, 1183},
    {pg_oid::kTimestamptz, 1185}, {pg_oid::kInterval, 1187}, {pg_oid::kNumeric, 1231},
    {pg_oid::kTimetz, 1270},      {pg_oid::kUuid, 2951},     {pg_oid::kJson, 199},
    {pg_oid::kJsonb, 3807},
}};

const ArrayType* FindArrayTypeByElementOid(uint32_t element_oid) {
  const auto* const type = std::ranges::find(kArrayTypes, element_oid, &ArrayType::element_oid);
  return type == kArrayTypes.end() ? nullptr : type;
}

const ArrayType* FindArrayTypeByArrayOid(uint32_t array_oid) {
  const auto* const type = std::ranges::find(kArrayTypes, array_oid, &ArrayType::array_oid);
  return type == kArrayTypes.end() ? nullptr : type;
}

constexpr std::array<PgOidType, 22> kPgOidTypes = {{
    {pg_oid::kBool, true, "boolean", "bool"},
    {pg_oid::kBytea, true, "bytea", "bytea"},
    {pg_oid::kName, true, "name", "name"},
    {pg_oid::kInt8, true, "bigint", "int8"},
    {pg_oid::kInt2, true, "smallint", "int2"},
    {pg_oid::kInt4, true, "integer", "int4"},
    {pg_oid::kText, true, "text", "text"},
    {pg_oid::kOid, false, "oid", nullptr},
    {pg_oid::kJson, true, "json", "json"},
    {pg_oid::kFloat4, true, "real", "float4"},
    {pg_oid::kFloat8, true, "double precision", "float8"},
    {pg_oid::kBpchar, true, "character", "bpchar"},
    {pg_oid::kVarchar, true, "character varying", "varchar"},
    {pg_oid::kDate, true, "date", "date"},
    {pg_oid::kTime, true, "time", "time"},
    {pg_oid::kTimestamp, true, "timestamp", "timestamp"},
    {pg_oid::kTimestamptz, true, "timestamp with time zone", "timestamptz"},
    {pg_oid::kInterval, false, "interval", "interval"},
    {pg_oid::kTimetz, false, "time with time zone", "timetz"},
    {pg_oid::kNumeric, true, "numeric", "numeric"},
    {pg_oid::kUuid, true, "uuid", "uuid"},
    {pg_oid::kJsonb, true, "jsonb", "jsonb"},
}};

const PgOidType* FindOidType(uint32_t oid) {
  const auto* const type = std::ranges::find(kPgOidTypes, oid, &PgOidType::oid);
  return type == kPgOidTypes.end() ? nullptr : type;
}

bool WriteCell(Buffer& out, std::string_view bytes, std::string& error) {
  return AppendRowField(out, bytes, error);
}

template <class T>
std::string NumericText(T value) {
  std::array<char, 32> text{};
  const auto result = std::to_chars(text.data(), text.data() + text.size(), value);
  return {text.data(), static_cast<size_t>(std::distance(text.data(), result.ptr))};
}

template <class T>
std::string FloatText(T value, int extra_float_digits) {
  if (std::isnan(value)) {
    return "NaN";
  }
  if (std::isinf(value)) {
    return value < 0 ? "-Infinity" : "Infinity";
  }
  if (extra_float_digits > 0) {
    return NumericText(value);
  }
  std::array<char, 64> text{};
  int digits = std::numeric_limits<T>::digits10 + extra_float_digits;
  if (digits < 1) {
    digits = 1;
  }
  const auto result = std::to_chars(text.data(), text.data() + text.size(), value,
                                    std::chars_format::general, digits);
  return {text.data(), static_cast<size_t>(std::distance(text.data(), result.ptr))};
}

std::string_view BooleanText(bool value) {
  return value ? "t" : "f";
}

std::string ByteaText(std::string_view bytes) {
  return ByteaHex(bytes);
}

}

uint32_t ArrayOidFor(uint32_t element_oid) {
  const ArrayType* const type = FindArrayTypeByElementOid(element_oid);
  return type == nullptr ? 0 : type->array_oid;
}

uint32_t ArrayElementOid(uint32_t array_oid) {
  const ArrayType* const type = FindArrayTypeByArrayOid(array_oid);
  return type == nullptr ? 0 : type->element_oid;
}

const PgOidType* FindPgOidType(uint32_t oid) {
  return FindOidType(oid);
}

std::string_view PgTypeName(uint32_t oid) {
  const PgOidType* const type = FindOidType(oid);
  return type == nullptr ? std::string_view() : std::string_view(type->pg_name);
}

PgType MapLogicalType(const duckdb::LogicalType& type) {
  const duckdb::LogicalTypeId id = type.id();
  switch (id) {
    case duckdb::LogicalTypeId::BOOLEAN:
      return PgType{pg_oid::kBool, 1, -1};
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::UTINYINT:
      return PgType{pg_oid::kInt2, 2, -1};
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::USMALLINT:
      return PgType{pg_oid::kInt4, 4, -1};
    case duckdb::LogicalTypeId::BIGINT:
    case duckdb::LogicalTypeId::UINTEGER:
      return PgType{pg_oid::kInt8, 8, -1};
    case duckdb::LogicalTypeId::UBIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
    case duckdb::LogicalTypeId::UHUGEINT:
    case duckdb::LogicalTypeId::BIGNUM:
      return PgType{pg_oid::kNumeric, -1, -1};
    case duckdb::LogicalTypeId::FLOAT:
      return PgType{pg_oid::kFloat4, 4, -1};
    case duckdb::LogicalTypeId::DOUBLE:
      return PgType{pg_oid::kFloat8, 8, -1};
    case duckdb::LogicalTypeId::TIMESTAMP:
    case duckdb::LogicalTypeId::TIMESTAMP_SEC:
    case duckdb::LogicalTypeId::TIMESTAMP_MS:
    case duckdb::LogicalTypeId::TIMESTAMP_NS:
      return PgType{pg_oid::kTimestamp, 8, -1};
    case duckdb::LogicalTypeId::TIMESTAMP_TZ:
    case duckdb::LogicalTypeId::TIMESTAMP_TZ_NS:
      return PgType{pg_oid::kTimestamptz, 8, -1};
    case duckdb::LogicalTypeId::DATE:
      return PgType{pg_oid::kDate, 4, -1};
    case duckdb::LogicalTypeId::TIME:
    case duckdb::LogicalTypeId::TIME_NS:
      return PgType{pg_oid::kTime, 8, -1};
    case duckdb::LogicalTypeId::TIME_TZ:
      return PgType{pg_oid::kTimetz, 12, -1};
    case duckdb::LogicalTypeId::INTERVAL:
      return PgType{pg_oid::kInterval, 16, -1};
    case duckdb::LogicalTypeId::VARCHAR:
    case duckdb::LogicalTypeId::STRING_LITERAL:
    case duckdb::LogicalTypeId::ENUM:
      if (type.IsJSONType()) {
        return PgType{pg_oid::kJsonb, -1, -1};
      }
      return PgType{pg_oid::kVarchar, -1, -1};
    case duckdb::LogicalTypeId::BLOB:
      return PgType{pg_oid::kBytea, -1, -1};
    case duckdb::LogicalTypeId::UUID:
      return PgType{pg_oid::kUuid, 16, -1};
    case duckdb::LogicalTypeId::DECIMAL: {
      const uint8_t width = duckdb::DecimalType::GetWidth(type);
      const uint8_t scale = duckdb::DecimalType::GetScale(type);
      auto decimal = PgType{pg_oid::kNumeric, -1, -1};
      decimal.modifier = static_cast<int32_t>((static_cast<uint32_t>(width) << 16U) |
                                              static_cast<uint32_t>(scale)) +
                         4;
      return decimal;
    }
    case duckdb::LogicalTypeId::LIST:
    case duckdb::LogicalTypeId::ARRAY: {
      const PgType element = MapLogicalType(ArrayElementType(type));
      return PgType{ArrayOidFor(element.oid), -1, element.modifier};
    }
    case duckdb::LogicalTypeId::STRUCT:
    case duckdb::LogicalTypeId::MAP:
    case duckdb::LogicalTypeId::UNION:
    case duckdb::LogicalTypeId::VARIANT:
    case duckdb::LogicalTypeId::GEOMETRY:
      return PgType{pg_oid::kVarchar, -1, -1};
    case duckdb::LogicalTypeId::SQLNULL:
      return PgType{pg_oid::kText, -1, -1};
    default:
      return PgType{pg_oid::kVarchar, -1, -1};
  }
}

FieldDescription MakeFieldDescription(const std::string& name, const duckdb::LogicalType& type) {
  const PgType mapped = MapLogicalType(type);
  FieldDescription field;
  field.name = name;
  field.type_oid = mapped.oid;
  field.type_size = mapped.size;
  field.type_modifier = mapped.modifier;
  field.format = kFormatText;
  return field;
}

std::string FormatTimestampZoneText(const duckdb::Value& value, duckdb::ClientContext& context) {
  return value.CastAs(context, duckdb::LogicalType::VARCHAR).ToString();
}

namespace {

std::string RenderArrayText(const duckdb::Value& value, duckdb::ClientContext& context,
                            int extra_float_digits);

bool ArrayElementNeedsQuotes(std::string_view text) {
  if (text.empty() || EqualFold(text, "null")) {
    return true;
  }
  return std::ranges::any_of(text, [](char c) {
    return c == '{' || c == '}' || c == ',' || c == '"' || c == '\\' || IsAsciiSpace(c);
  });
}

std::string QuoteArrayElement(std::string_view text) {
  if (!ArrayElementNeedsQuotes(text)) {
    return std::string(text);
  }
  std::string quoted = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      quoted.push_back('\\');
    }
    quoted.push_back(c);
  }
  quoted.push_back('"');
  return quoted;
}

std::string RenderScalarText(const duckdb::Value& value, duckdb::ClientContext& context,
                             int extra_float_digits) {
  switch (value.type().id()) {
    case duckdb::LogicalTypeId::BOOLEAN:
      return std::string(BooleanText(value.GetValue<bool>()));
    case duckdb::LogicalTypeId::TINYINT:
      return std::to_string(value.GetValue<int8_t>());
    case duckdb::LogicalTypeId::SMALLINT:
      return std::to_string(value.GetValue<int16_t>());
    case duckdb::LogicalTypeId::INTEGER:
      return std::to_string(value.GetValue<int32_t>());
    case duckdb::LogicalTypeId::BIGINT:
      return std::to_string(value.GetValue<int64_t>());
    case duckdb::LogicalTypeId::UTINYINT:
      return std::to_string(value.GetValue<uint8_t>());
    case duckdb::LogicalTypeId::USMALLINT:
      return std::to_string(value.GetValue<uint16_t>());
    case duckdb::LogicalTypeId::UINTEGER:
      return std::to_string(value.GetValue<uint32_t>());
    case duckdb::LogicalTypeId::UBIGINT:
      return std::to_string(value.GetValue<uint64_t>());
    case duckdb::LogicalTypeId::FLOAT:
      return FloatText(value.GetValue<float>(), extra_float_digits);
    case duckdb::LogicalTypeId::DOUBLE:
      return FloatText(value.GetValue<double>(), extra_float_digits);
    case duckdb::LogicalTypeId::VARCHAR:
    case duckdb::LogicalTypeId::STRING_LITERAL:
      return {duckdb::StringValue::Get(value)};
    case duckdb::LogicalTypeId::BLOB:
      return ByteaText(duckdb::StringValue::Get(value));
    case duckdb::LogicalTypeId::TIMESTAMP_TZ:
    case duckdb::LogicalTypeId::TIMESTAMP_TZ_NS:
      return FormatTimestampZoneText(value, context);
    default:
      return value.CastAs(context, duckdb::LogicalType::VARCHAR).ToString();
  }
}

std::string RenderArrayText(const duckdb::Value& value, duckdb::ClientContext& context,
                            int extra_float_digits) {
  struct Frame {
    const duckdb::Value* value;
    size_t child_index;
  };
  std::vector<Frame> stack;
  stack.push_back({&value, 0});
  std::string out = "{";
  while (!stack.empty()) {
    Frame& frame = stack.back();
    const auto& children = ArrayElements(*frame.value);
    if (frame.child_index >= children.size()) {
      out.push_back('}');
      stack.pop_back();
      continue;
    }
    if (frame.child_index > 0) {
      out.push_back(',');
    }
    const duckdb::Value& child = children[frame.child_index++];
    if (child.IsNull()) {
      out += "NULL";
      continue;
    }
    const duckdb::LogicalTypeId id = child.type().id();
    if (id == duckdb::LogicalTypeId::LIST || id == duckdb::LogicalTypeId::ARRAY) {
      out.push_back('{');
      stack.push_back({&child, 0});
      continue;
    }
    out += QuoteArrayElement(RenderScalarText(child, context, extra_float_digits));
  }
  return out;
}

}

template <class T>
T FlatValueAt(const duckdb::Vector& vector, duckdb::idx_t row) {
  return std::span<const T>(duckdb::FlatVector::GetData<T>(vector), vector.size())[row];
}

namespace {

std::string UnsignedDigits(uint64_t value) {
  std::array<char, 32> buffer{};
  const auto result = std::to_chars(buffer.begin(), buffer.end(), value);
  return {buffer.data(), static_cast<size_t>(std::distance(buffer.begin(), result.ptr))};
}

void AppendPadded(std::string& text, int32_t value, size_t width) {
  const std::string digits = std::to_string(value);
  text.append(width - digits.size(), '0');
  text += digits;
}

std::string FormatDateText(duckdb::date_t date) {
  if (!date.IsFinite()) {
    return duckdb::Date::ToInfinity(date);
  }
  int32_t year = 0;
  int32_t month = 0;
  int32_t day = 0;
  duckdb::Date::Convert(date, year, month, day);
  const bool add_bc = year <= 0;
  if (add_bc) {
    year = -year + 1;
  }
  size_t year_length = 4;
  year_length += year >= 10000 ? 1 : 0;
  year_length += year >= 100000 ? 1 : 0;
  year_length += year >= 1000000 ? 1 : 0;
  year_length += year >= 10000000 ? 1 : 0;
  std::string text;
  AppendPadded(text, year, year_length);
  text.push_back('-');
  AppendPadded(text, month, 2);
  text.push_back('-');
  AppendPadded(text, day, 2);
  if (add_bc) {
    text += " (BC)";
  }
  return text;
}

std::string FormatTimeWithNanosText(duckdb::dtime_t micros, int32_t nanos) {
  std::string text = duckdb::Time::ToString(micros);
  if (nanos == 0) {
    return text;
  }
  if (text.size() == 8) {
    text += ".000000";
  } else {
    text.append(static_cast<size_t>(15) - text.size(), '0');
  }
  std::string nano = std::to_string(nanos);
  nano.insert(0, static_cast<size_t>(3) - nano.size(), '0');
  while (!nano.empty() && nano.back() == '0') {
    nano.pop_back();
  }
  text += nano;
  return text;
}

std::string FormatTimeNanosText(duckdb::dtime_ns_t time) {
  constexpr int64_t kScaling = duckdb::dtime_ns_t::PRECISION / duckdb::dtime_t::PRECISION;
  const auto nanos = static_cast<int32_t>(time.value % kScaling);
  const duckdb::dtime_t micros(time.value / kScaling);
  return FormatTimeWithNanosText(micros, nanos);
}

std::string FormatTimeZoneText(const duckdb::dtime_tz_t& time) {
  std::string text = duckdb::Time::ToString(time.time());
  const int32_t offset = time.offset();
  const bool negative = offset < 0;
  const int32_t magnitude = negative ? -offset : offset;
  const int32_t hours = magnitude / duckdb::Interval::SECS_PER_HOUR;
  const int32_t minutes =
      (magnitude % duckdb::Interval::SECS_PER_HOUR) / duckdb::Interval::SECS_PER_MINUTE;
  const int32_t seconds = magnitude % duckdb::Interval::SECS_PER_MINUTE;
  text.push_back(negative ? '-' : '+');
  if (hours < 100) {
    AppendPadded(text, hours, 2);
  } else {
    text += std::to_string(hours);
  }
  if (minutes != 0 || seconds != 0) {
    text.push_back(':');
    AppendPadded(text, minutes, 2);
  }
  if (seconds != 0) {
    text.push_back(':');
    AppendPadded(text, seconds, 2);
  }
  return text;
}

std::string FormatTimestampText(duckdb::timestamp_t value) {
  return duckdb::Timestamp::ToString(value);
}

std::string FormatTimestampNanosText(duckdb::timestamp_ns_t value) {
  if (!value.IsFinite()) {
    return duckdb::Date::ToInfinity(value);
  }
  duckdb::date_t date{};
  duckdb::dtime_t time{};
  int32_t nanos = 0;
  duckdb::Timestamp::Convert(value, date, time, nanos);
  std::string text = duckdb::Date::ToString(date);
  text.push_back(' ');
  text += FormatTimeWithNanosText(time, nanos);
  return text;
}

std::string FormatDecimalDigits(std::string digits, bool negative,
                                const duckdb::LogicalType& type) {
  const uint8_t width = duckdb::DecimalType::GetWidth(type);
  const uint8_t scale = duckdb::DecimalType::GetScale(type);
  std::string text;
  if (negative) {
    text.push_back('-');
  }
  if (scale == 0) {
    text += digits;
    return text;
  }
  const auto scale_size = static_cast<size_t>(scale);
  if (digits.size() < scale_size) {
    digits.insert(0, scale_size - digits.size(), '0');
  }
  const size_t integer_length = digits.size() - scale_size;
  if (width > scale) {
    if (integer_length == 0) {
      text.push_back('0');
    } else {
      text.append(digits, 0, integer_length);
    }
  }
  text.push_back('.');
  text.append(digits, integer_length, scale_size);
  return text;
}

template <class T>
std::string FormatDecimalText(T value, const duckdb::LogicalType& type) {
  using Unsigned = std::make_unsigned_t<T>;

  const bool negative = value < 0;
  auto magnitude = static_cast<Unsigned>(value);
  if (negative) {
    magnitude = static_cast<Unsigned>(Unsigned{0} - magnitude);
  }
  return FormatDecimalDigits(UnsignedDigits(static_cast<uint64_t>(magnitude)), negative, type);
}

std::string FormatHugeintDecimalText(duckdb::hugeint_t value, const duckdb::LogicalType& type) {
  std::string digits = duckdb::Hugeint::ToString(value);
  const bool negative = !digits.empty() && digits.front() == '-';
  if (negative) {
    digits.erase(digits.begin());
  }
  return FormatDecimalDigits(std::move(digits), negative, type);
}

std::string FormatEnumText(const duckdb::LogicalType& type, const duckdb::Vector& vector,
                           duckdb::idx_t row) {
  const duckdb::Vector& dictionary = duckdb::EnumType::GetValuesInsertOrder(type);
  const std::span<const duckdb::string_t> names(
      duckdb::FlatVector::GetData<duckdb::string_t>(dictionary),
      static_cast<size_t>(duckdb::EnumType::GetSize(type)));
  switch (type.InternalType()) {
    case duckdb::PhysicalType::UINT8:
      return names[FlatValueAt<uint8_t>(vector, row)].GetString();
    case duckdb::PhysicalType::UINT16:
      return names[FlatValueAt<uint16_t>(vector, row)].GetString();
    case duckdb::PhysicalType::UINT32:
      return names[FlatValueAt<uint32_t>(vector, row)].GetString();
    default:
      break;
  }
  return {};
}

}

std::string RenderValueText(const ResultStream& stream, const duckdb::LogicalType& type,
                            CellRef cell, duckdb::ClientContext& context, int extra_float_digits) {
  const duckdb::Vector& vector = stream.Column(cell.column);
  const duckdb::idx_t row = cell.row;
  switch (type.id()) {
    case duckdb::LogicalTypeId::BOOLEAN:
      return std::string(BooleanText(FlatValueAt<bool>(vector, row)));
    case duckdb::LogicalTypeId::TINYINT:
      return std::to_string(FlatValueAt<int8_t>(vector, row));
    case duckdb::LogicalTypeId::SMALLINT:
      return std::to_string(FlatValueAt<int16_t>(vector, row));
    case duckdb::LogicalTypeId::INTEGER:
      return std::to_string(FlatValueAt<int32_t>(vector, row));
    case duckdb::LogicalTypeId::BIGINT:
      return std::to_string(FlatValueAt<int64_t>(vector, row));
    case duckdb::LogicalTypeId::UTINYINT:
      return std::to_string(FlatValueAt<uint8_t>(vector, row));
    case duckdb::LogicalTypeId::USMALLINT:
      return std::to_string(FlatValueAt<uint16_t>(vector, row));
    case duckdb::LogicalTypeId::UINTEGER:
      return std::to_string(FlatValueAt<uint32_t>(vector, row));
    case duckdb::LogicalTypeId::UBIGINT:
      return std::to_string(FlatValueAt<uint64_t>(vector, row));
    case duckdb::LogicalTypeId::FLOAT:
      return FloatText(FlatValueAt<float>(vector, row), extra_float_digits);
    case duckdb::LogicalTypeId::DOUBLE:
      return FloatText(FlatValueAt<double>(vector, row), extra_float_digits);
    case duckdb::LogicalTypeId::VARCHAR:
    case duckdb::LogicalTypeId::STRING_LITERAL:
      return std::string(FlatValueAt<duckdb::string_t>(vector, row).GetString());
    case duckdb::LogicalTypeId::BLOB:
      return ByteaText(FlatValueAt<duckdb::string_t>(vector, row).GetString());
    case duckdb::LogicalTypeId::LIST:
    case duckdb::LogicalTypeId::ARRAY:
      return RenderArrayText(stream.GetValue(cell), context, extra_float_digits);
    case duckdb::LogicalTypeId::DATE:
      return FormatDateText(FlatValueAt<duckdb::date_t>(vector, row));
    case duckdb::LogicalTypeId::TIME:
      return duckdb::Time::ToString(FlatValueAt<duckdb::dtime_t>(vector, row));
    case duckdb::LogicalTypeId::TIME_NS:
      return FormatTimeNanosText(FlatValueAt<duckdb::dtime_ns_t>(vector, row));
    case duckdb::LogicalTypeId::TIME_TZ:
      return FormatTimeZoneText(FlatValueAt<duckdb::dtime_tz_t>(vector, row));
    case duckdb::LogicalTypeId::TIMESTAMP:
      return FormatTimestampText(FlatValueAt<duckdb::timestamp_t>(vector, row));
    case duckdb::LogicalTypeId::TIMESTAMP_SEC:
      return FormatTimestampText(
          duckdb::Cast::Operation<duckdb::timestamp_sec_t, duckdb::timestamp_t>(
              FlatValueAt<duckdb::timestamp_sec_t>(vector, row)));
    case duckdb::LogicalTypeId::TIMESTAMP_MS:
      return FormatTimestampText(
          duckdb::Cast::Operation<duckdb::timestamp_ms_t, duckdb::timestamp_t>(
              FlatValueAt<duckdb::timestamp_ms_t>(vector, row)));
    case duckdb::LogicalTypeId::TIMESTAMP_NS:
      return FormatTimestampNanosText(FlatValueAt<duckdb::timestamp_ns_t>(vector, row));
    case duckdb::LogicalTypeId::TIMESTAMP_TZ:
    case duckdb::LogicalTypeId::TIMESTAMP_TZ_NS:
      return FormatTimestampZoneText(stream.GetValue(cell), context);
    case duckdb::LogicalTypeId::INTERVAL:
      return duckdb::Interval::ToString(FlatValueAt<duckdb::interval_t>(vector, row));
    case duckdb::LogicalTypeId::DECIMAL: {
      switch (type.InternalType()) {
        case duckdb::PhysicalType::INT16:
          return FormatDecimalText(FlatValueAt<int16_t>(vector, row), type);
        case duckdb::PhysicalType::INT32:
          return FormatDecimalText(FlatValueAt<int32_t>(vector, row), type);
        case duckdb::PhysicalType::INT64:
          return FormatDecimalText(FlatValueAt<int64_t>(vector, row), type);
        case duckdb::PhysicalType::INT128:
          return FormatHugeintDecimalText(FlatValueAt<duckdb::hugeint_t>(vector, row), type);
        default:
          break;
      }
      break;
    }
    case duckdb::LogicalTypeId::HUGEINT:
      return duckdb::Hugeint::ToString(FlatValueAt<duckdb::hugeint_t>(vector, row));
    case duckdb::LogicalTypeId::UHUGEINT:
      return duckdb::Uhugeint::ToString(FlatValueAt<duckdb::uhugeint_t>(vector, row));
    case duckdb::LogicalTypeId::BIGNUM:
      return duckdb::Bignum::BignumToVarchar(FlatValueAt<duckdb::bignum_t>(vector, row));
    case duckdb::LogicalTypeId::UUID:
      return duckdb::UUID::ToString(FlatValueAt<duckdb::hugeint_t>(vector, row));
    case duckdb::LogicalTypeId::ENUM:
      return FormatEnumText(type, vector, row);
    default:
      break;
  }
  const duckdb::Value value = stream.GetValue(cell);
  return value.CastAs(context, duckdb::LogicalType::VARCHAR).ToString();
}

bool AppendValueText(Buffer& out, const ResultStream& stream, const duckdb::LogicalType& type,
                     CellRef cell, duckdb::ClientContext& context, int extra_float_digits,
                     std::string& error) {
  if (stream.IsNull(cell)) {
    out.WriteInt32(-1);
    return true;
  }
  return WriteCell(out, RenderValueText(stream, type, cell, context, extra_float_digits), error);
}

bool AppendValueBinary(Buffer& out, const ResultStream& stream, const duckdb::LogicalType& type,
                       CellRef cell, std::string& error) {
  if (stream.IsNull(cell)) {
    out.WriteInt32(-1);
    return true;
  }
  std::string payload;
  const BinaryValueStatus status = EncodeBinaryValue(stream.GetValue(cell), type, payload);
  if (status != BinaryValueStatus::Ok) {
    error = status == BinaryValueStatus::OutOfRange
                ? std::string(
                      "an array element is larger than the 4-byte length prefix of the "
                      "binary format can carry")
                : std::string(
                      "the value cannot be represented in the binary array format: a NULL "
                      "sub-array or a ragged nesting has no PostgreSQL binary "
                      "representation");
    return false;
  }
  return WriteCell(out, payload, error);
}

}
