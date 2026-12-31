#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::pgwire::AppendBigEndian16;
using ::hyleon::pgwire::AppendBigEndian32;
using ::hyleon::pgwire::AppendBigEndian64;
using ::hyleon::pgwire::ArrayElementOid;
using ::hyleon::pgwire::ArrayOidFor;
using ::hyleon::pgwire::BinaryTypeName;
using ::hyleon::pgwire::BinaryValueStatus;
using ::hyleon::pgwire::CopyValue;
using ::hyleon::pgwire::CopyValueToValue;
using ::hyleon::pgwire::DecodeBinaryValue;
using ::hyleon::pgwire::EncodeBinaryValue;
using ::hyleon::pgwire::FindPgOidType;
using ::hyleon::pgwire::kCopyMaxDataSize;
using ::hyleon::pgwire::kMaxDecodedArrayElements;
using ::hyleon::pgwire::kPostgresEpochDays;
using ::hyleon::pgwire::kPostgresEpochMicros;
using ::hyleon::pgwire::MapLogicalType;
using ::hyleon::pgwire::PgTypeName;
using ::hyleon::pgwire::ReadBigEndianUInt32;
using ::hyleon::pgwire::SupportsBinaryType;

namespace pg_oid = ::hyleon::pgwire::pg_oid;

std::string NumericPayload(int16_t digit_count, int16_t weight, uint16_t sign, uint16_t scale,
                           std::initializer_list<uint16_t> digits) {
  std::string payload;
  AppendBigEndian16(payload, static_cast<uint16_t>(digit_count));
  AppendBigEndian16(payload, static_cast<uint16_t>(weight));
  AppendBigEndian16(payload, sign);
  AppendBigEndian16(payload, scale);
  for (const uint16_t digit : digits) {
    AppendBigEndian16(payload, digit);
  }
  return payload;
}

std::string EncodeScalar(const duckdb::Value& value, const duckdb::LogicalType& type) {
  std::string payload;
  REQUIRE((EncodeBinaryValue(value, type, payload) == BinaryValueStatus::Ok));
  return payload;
}

std::string Int4Element(int32_t value) {
  std::string element;
  AppendBigEndian32(element, 4);
  AppendBigEndian32(element, static_cast<uint32_t>(value));
  return element;
}

std::string ArrayPayload(const std::vector<int32_t>& dims, uint32_t element_oid, bool has_null,
                         std::string_view elements) {
  std::string payload;
  AppendBigEndian32(payload, static_cast<uint32_t>(dims.size()));
  AppendBigEndian32(payload, has_null ? 1U : 0U);
  AppendBigEndian32(payload, element_oid);
  for (const int32_t size : dims) {
    AppendBigEndian32(payload, static_cast<uint32_t>(size));
    AppendBigEndian32(payload, 1);
  }
  payload.append(elements);
  return payload;
}

TEST_CASE("a json column is reported as jsonb", "[pgwire_binary_types]") {
  REQUIRE((MapLogicalType(duckdb::LogicalType::JSON()).oid == pg_oid::kJsonb));
  REQUIRE((EncodeScalar(duckdb::Value("{\"a\":1}"), duckdb::LogicalType::JSON()) ==
           std::string("\x01{\"a\":1}")));
}

TEST_CASE("a jsonb value loses nothing when it comes back", "[pgwire_binary_types]") {
  CopyValue value;
  REQUIRE((DecodeBinaryValue(pg_oid::kJsonb, std::string_view("\x01{\"a\":1}", 8), value) ==
           BinaryValueStatus::Ok));
  REQUIRE((value.bytes == "{\"a\":1}"));

  REQUIRE((DecodeBinaryValue(pg_oid::kJsonb, std::string_view("{\"a\":1}", 7), value) ==
           BinaryValueStatus::Malformed));
}

TEST_CASE("a uuid column is reported as uuid", "[pgwire_binary_types]") {
  REQUIRE((MapLogicalType(duckdb::LogicalType(duckdb::LogicalTypeId::UUID)).oid == pg_oid::kUuid));
  REQUIRE(
      (EncodeScalar(duckdb::Value("11111111-1111-1111-1111-111111111111"),
                    duckdb::LogicalType(duckdb::LogicalTypeId::UUID)) == std::string(16, '\x11')));

  const std::string dead_beef =
      std::string("\xde\xad\xbe\xef\xde\xad\xbe\xef\xde\xad\xbe\xef\xde\xad\xbe\xef", 16);
  REQUIRE((EncodeScalar(duckdb::Value("deadbeef-dead-beef-dead-beefdeadbeef"),
                        duckdb::LogicalType(duckdb::LogicalTypeId::UUID)) == dead_beef));
  REQUIRE((EncodeScalar(duckdb::Value("DEADBEEF-DEAD-BEEF-DEAD-BEEFDEADBEEF"),
                        duckdb::LogicalType(duckdb::LogicalTypeId::UUID)) == dead_beef));

  CopyValue value;
  REQUIRE(
      (DecodeBinaryValue(pg_oid::kUuid, std::string(16, '\x11'), value) == BinaryValueStatus::Ok));
  REQUIRE((value.bytes == "11111111-1111-1111-1111-111111111111"));
}

TEST_CASE("a uuid that cannot be decoded is reported as malformed", "[pgwire_binary_types]") {
  std::string payload;
  REQUIRE((EncodeBinaryValue(duckdb::Value("11111111-1111-1111-1111-11111111111z"),
                             duckdb::LogicalType(duckdb::LogicalTypeId::UUID),
                             payload) == BinaryValueStatus::Malformed));
  REQUIRE(payload.empty());
  REQUIRE((EncodeBinaryValue(duckdb::Value("1111111111111111111111111111111"),
                             duckdb::LogicalType(duckdb::LogicalTypeId::UUID),
                             payload) == BinaryValueStatus::Malformed));
  REQUIRE(payload.empty());
}

TEST_CASE("an array is decoded as the element type its declaration names",
          "[pgwire_binary_types]") {
  std::string payload;
  AppendBigEndian32(payload, 1);
  AppendBigEndian32(payload, 0);
  AppendBigEndian32(payload, pg_oid::kText);
  AppendBigEndian32(payload, 2);
  AppendBigEndian32(payload, 1);
  for (const std::string_view element : {"a", "b"}) {
    AppendBigEndian32(payload, static_cast<uint32_t>(element.size()));
    payload.append(element);
  }

  CopyValue value;
  REQUIRE((DecodeBinaryValue(1009, payload, value) == BinaryValueStatus::Ok));
  REQUIRE((value.kind == CopyValue::Kind::Array));
  REQUIRE((value.element_oid == pg_oid::kText));
  REQUIRE((value.elements.size() == 2));
  REQUIRE((value.elements[0].bytes == "a"));
  REQUIRE((value.elements[1].bytes == "b"));
}

struct ArrayDecodeReject {
  const char* name;
  BinaryValueStatus status;
  std::vector<std::string> payloads;
};

std::vector<ArrayDecodeReject> ArrayDecodeRejects() {
  std::string truncated_dimensions;
  AppendBigEndian32(truncated_dimensions, 6);
  AppendBigEndian32(truncated_dimensions, 0);
  AppendBigEndian32(truncated_dimensions, pg_oid::kInt4);

  constexpr uint32_t kHugeDimension = 1U << 30U;
  const std::string overflowing_elements =
      ArrayPayload({static_cast<int32_t>(kHugeDimension), static_cast<int32_t>(kHugeDimension),
                    static_cast<int32_t>(kHugeDimension)},
                   pg_oid::kInt4, false, std::string_view());

  const std::string mismatched_element_type =
      ArrayPayload({2}, pg_oid::kText, false, Int4Element(1) + Int4Element(2));

  const std::string nested = ArrayPayload({1}, pg_oid::kInt4, false, Int4Element(7));
  const std::string array_element_type = ArrayPayload({1}, 1007, false, nested);

  std::vector<std::string> invalid_flags;
  for (const uint32_t flags : {2U, 0xFFFFFFFFU}) {
    std::string payload;
    AppendBigEndian32(payload, 1);
    AppendBigEndian32(payload, flags);
    AppendBigEndian32(payload, pg_oid::kInt4);
    AppendBigEndian32(payload, 1);
    AppendBigEndian32(payload, 1);
    AppendBigEndian32(payload, 4);
    AppendBigEndian32(payload, 1);
    invalid_flags.push_back(payload);
  }

  constexpr uint32_t kDimensions = 7;
  const std::string too_many_dimensions =
      ArrayPayload(std::vector<int32_t>(kDimensions, 1), pg_oid::kInt4, false, std::string_view());

  return {
      {"an array claiming more dimensions than its payload holds is truncated",
       BinaryValueStatus::Truncated,
       {truncated_dimensions}},
      {"an array whose element count overflows is truncated",
       BinaryValueStatus::Truncated,
       {overflowing_elements}},
      {"an array whose payload names a different element type is rejected",
       BinaryValueStatus::Malformed,
       {mismatched_element_type}},
      {"an array whose payload names an array element type is rejected",
       BinaryValueStatus::Malformed,
       {array_element_type}},
      {"an array whose flags are neither zero nor one is rejected", BinaryValueStatus::Malformed,
       invalid_flags},
      {"an array of more than six dimensions is rejected",
       BinaryValueStatus::TooDeep,
       {too_many_dimensions}},
  };
}

TEST_CASE("array decoding rejects payloads the binary format cannot accept",
          "[pgwire_binary_types]") {
  for (const ArrayDecodeReject& row : ArrayDecodeRejects()) {
    INFO(row.name);
    for (const std::string& payload : row.payloads) {
      CopyValue value;
      REQUIRE((DecodeBinaryValue(1007, payload, value) == row.status));
      if (row.status == BinaryValueStatus::Malformed) {
        REQUIRE((value.kind == CopyValue::Kind::Null));
        REQUIRE(value.elements.empty());
      }
    }
  }
}

TEST_CASE("a binary time outside one day is refused on the way in", "[pgwire_binary_types]") {
  constexpr int64_t kLastMicros = 86399999999LL;
  const std::vector<int64_t> accepted = {0, kLastMicros};
  for (const int64_t micros : accepted) {
    INFO("micros=" << micros);
    std::string payload;
    AppendBigEndian64(payload, static_cast<uint64_t>(micros));
    CopyValue value;
    REQUIRE((DecodeBinaryValue(pg_oid::kTime, payload, value) == BinaryValueStatus::Ok));
    REQUIRE((value.kind == CopyValue::Kind::Time));
    REQUIRE((value.integer == micros));
  }

  const std::vector<int64_t> rejected = {-1, kLastMicros + 1};
  for (const int64_t micros : rejected) {
    INFO("micros=" << micros);
    std::string payload;
    AppendBigEndian64(payload, static_cast<uint64_t>(micros));
    CopyValue value;
    REQUIRE(
        (DecodeBinaryValue(pg_oid::kTime, payload, value) == BinaryValueStatus::ValueOutOfRange));
  }

  std::string infinity;
  AppendBigEndian64(infinity, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
  CopyValue value;
  REQUIRE((DecodeBinaryValue(pg_oid::kTime, infinity, value) == BinaryValueStatus::Ok));
  REQUIRE((value.integer == std::numeric_limits<int64_t>::max()));
  std::string beyond;
  AppendBigEndian64(beyond, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) - 1);
  REQUIRE((DecodeBinaryValue(pg_oid::kTime, beyond, value) == BinaryValueStatus::ValueOutOfRange));
}

TEST_CASE("a numeric sign nothing writes is refused on the way in", "[pgwire_binary_types]") {
  CopyValue value;
  const std::string nan = NumericPayload(0, 0, 0xC000, 0, {});
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, nan, value) == BinaryValueStatus::Ok));
  REQUIRE((value.kind == CopyValue::Kind::Text));
  REQUIRE((value.bytes == "NaN"));

  std::string encoded;
  REQUIRE((EncodeBinaryValue(duckdb::Value("NaN"), duckdb::LogicalType::DECIMAL(4, 1), encoded) ==
           BinaryValueStatus::Ok));
  CopyValue decoded;
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, encoded, decoded) == BinaryValueStatus::Ok));
  REQUIRE((decoded.bytes == "NaN"));

  const std::vector<uint16_t> refused = {0xD000, 0xF000};
  for (const uint16_t sign : refused) {
    INFO("sign=" << sign);
    const std::string payload = NumericPayload(0, 0, sign, 0, {});
    CopyValue infinity;
    REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, payload, infinity) ==
             BinaryValueStatus::ValueOutOfRange));
    REQUIRE((infinity.kind == CopyValue::Kind::Null));
  }

  const std::string bad_sign = NumericPayload(0, 0, 0x1000, 0, {});
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, bad_sign, value) == BinaryValueStatus::InvalidSign));
}

TEST_CASE("an array's declared dimensions share one bound with its type depth",
          "[pgwire_binary_types]") {
  const std::array<int32_t, 3> depths = {1, 5, 6};
  for (const int32_t depth : depths) {
    INFO("depth=" << depth);
    std::string payload;
    AppendBigEndian32(payload, static_cast<uint32_t>(depth));
    AppendBigEndian32(payload, 0);
    AppendBigEndian32(payload, pg_oid::kInt4);
    for (int32_t dimension = 0; dimension < depth; dimension++) {
      AppendBigEndian32(payload, 1);
      AppendBigEndian32(payload, 1);
    }
    AppendBigEndian32(payload, 4);
    AppendBigEndian32(payload, 1);
    CopyValue value;
    REQUIRE((DecodeBinaryValue(1007, payload, value) == BinaryValueStatus::Ok));
    REQUIRE((value.dimensions.size() == static_cast<size_t>(depth)));
  }

  std::string too_deep;
  AppendBigEndian32(too_deep, 7);
  AppendBigEndian32(too_deep, 0);
  AppendBigEndian32(too_deep, pg_oid::kInt4);
  for (int32_t dimension = 0; dimension < 7; dimension++) {
    AppendBigEndian32(too_deep, 1);
    AppendBigEndian32(too_deep, 1);
  }
  AppendBigEndian32(too_deep, 4);
  AppendBigEndian32(too_deep, 1);
  CopyValue value;
  REQUIRE((DecodeBinaryValue(1007, too_deep, value) == BinaryValueStatus::TooDeep));

  duckdb::LogicalType nested = duckdb::LogicalType::INTEGER;
  for (int32_t level = 0; level < 7; level++) {
    nested = duckdb::LogicalType::LIST(nested);
  }
  std::string elements;
  uint32_t encoded_length = 4;
  for (int32_t level = 0; level < 7; level++) {
    std::string wrapped;
    AppendBigEndian32(wrapped, encoded_length);
    wrapped.append(elements);
    elements = std::move(wrapped);
    encoded_length = static_cast<uint32_t>(elements.size());
  }
  std::string deep_payload;
  AppendBigEndian32(deep_payload, 7);
  AppendBigEndian32(deep_payload, 0);
  AppendBigEndian32(deep_payload, ArrayElementOid(ArrayOidFor(pg_oid::kInt4)));
  for (int32_t dimension = 0; dimension < 7; dimension++) {
    AppendBigEndian32(deep_payload, 1);
    AppendBigEndian32(deep_payload, 1);
  }
  deep_payload.append(elements);
  CopyValue deep_value;
  REQUIRE((DecodeBinaryValue(ArrayOidFor(pg_oid::kInt4), deep_payload, deep_value) ==
           BinaryValueStatus::TooDeep));

  auto nested_value =
      duckdb::Value::LIST(duckdb::LogicalType::INTEGER, {duckdb::Value::INTEGER(1)});
  for (int32_t level = 0; level < 7; level++) {
    auto child = nested_value;
    nested_value = duckdb::Value::LIST(child.type(), {child});
  }
  std::string encoded;
  REQUIRE((EncodeBinaryValue(nested_value, nested_value.type(), encoded) ==
           BinaryValueStatus::TooDeep));
}

TEST_CASE("an array within the decoded element budget keeps every element",
          "[pgwire_binary_types]") {
  constexpr int32_t kElements = 100000;
  std::string elements;
  elements.reserve(static_cast<size_t>(kElements) * 4);
  for (int32_t element = 0; element < kElements; element++) {
    AppendBigEndian32(elements, 0xFFFFFFFFU);
  }

  CopyValue value;
  REQUIRE((DecodeBinaryValue(1007, ArrayPayload({kElements}, pg_oid::kInt4, true, elements),
                             value) == BinaryValueStatus::Ok));
  REQUIRE((value.kind == CopyValue::Kind::Array));
  REQUIRE((value.dimensions.size() == 1));
  REQUIRE((value.dimensions[0] == kElements));
  REQUIRE((value.elements.size() == static_cast<size_t>(kElements)));
  REQUIRE((value.elements.front().kind == CopyValue::Kind::Null));
  REQUIRE((value.elements.back().kind == CopyValue::Kind::Null));
}

TEST_CASE("an array whose declared elements outgrow the decoded budget is malformed",
          "[pgwire_binary_types]") {
  const size_t elements = kMaxDecodedArrayElements + 1;
  REQUIRE((elements <= static_cast<size_t>(std::numeric_limits<int32_t>::max())));
  std::string payload;
  AppendBigEndian32(payload, 1);
  AppendBigEndian32(payload, 1);
  AppendBigEndian32(payload, pg_oid::kInt4);
  AppendBigEndian32(payload, static_cast<uint32_t>(elements));
  AppendBigEndian32(payload, 1);
  payload.append(elements * 4, '\xff');

  CopyValue value;
  REQUIRE((DecodeBinaryValue(1007, payload, value) == BinaryValueStatus::Malformed));
  REQUIRE((value.kind == CopyValue::Kind::Null));
  REQUIRE(value.elements.empty());
}

TEST_CASE("the decoded array element budget stays inside one copy field", "[pgwire_binary_types]") {
  REQUIRE((kMaxDecodedArrayElements > 0));
  REQUIRE((kMaxDecodedArrayElements * sizeof(CopyValue) <= kCopyMaxDataSize));
}

TEST_CASE("a two-dimensional array decodes in row-major order", "[pgwire_binary_types]") {
  constexpr uint32_t kWidth = 2;
  constexpr uint32_t kHeight = 2;
  std::string payload;
  AppendBigEndian32(payload, 2);
  AppendBigEndian32(payload, 0);
  AppendBigEndian32(payload, pg_oid::kInt4);
  for (uint32_t dimension = 0; dimension < 2; dimension++) {
    AppendBigEndian32(payload, kWidth);
    AppendBigEndian32(payload, 1);
  }
  for (uint32_t element = 1; element <= 4; element++) {
    AppendBigEndian32(payload, 4);
    AppendBigEndian32(payload, element);
  }

  CopyValue value;
  REQUIRE((DecodeBinaryValue(1007, payload, value) == BinaryValueStatus::Ok));
  REQUIRE((value.kind == CopyValue::Kind::Array));
  REQUIRE((value.element_oid == pg_oid::kInt4));
  REQUIRE((value.dimensions.size() == 2));
  REQUIRE((value.dimensions[0] == static_cast<int32_t>(kHeight)));
  REQUIRE((value.dimensions[1] == static_cast<int32_t>(kWidth)));
  REQUIRE((value.elements.size() == 4));
  REQUIRE((value.elements[0].integer == 1));
  REQUIRE((value.elements[3].integer == 4));
}

TEST_CASE("one and two dimensional arrays round trip through the declared element oid",
          "[pgwire_binary_types]") {
  const duckdb::LogicalType flat_type = duckdb::LogicalType::LIST(duckdb::LogicalType::INTEGER);
  const duckdb::Value flat = duckdb::Value::LIST(
      duckdb::LogicalType::INTEGER, {duckdb::Value::INTEGER(1), duckdb::Value::INTEGER(2)});
  const uint32_t flat_oid = MapLogicalType(flat_type).oid;
  REQUIRE((flat_oid == 1007));

  CopyValue flat_value;
  REQUIRE((DecodeBinaryValue(flat_oid, EncodeScalar(flat, flat_type), flat_value) ==
           BinaryValueStatus::Ok));
  REQUIRE((flat_value.element_oid == pg_oid::kInt4));
  REQUIRE((flat_value.dimensions == std::vector<int32_t>{2}));
  REQUIRE((flat_value.elements.size() == 2));

  const duckdb::LogicalType grid_type = duckdb::LogicalType::LIST(flat_type);
  const duckdb::Value grid = duckdb::Value::LIST(flat_type, {flat, flat});
  const uint32_t grid_oid = MapLogicalType(grid_type).oid;
  REQUIRE((grid_oid == 1007));

  CopyValue grid_value;
  REQUIRE((DecodeBinaryValue(grid_oid, EncodeScalar(grid, grid_type), grid_value) ==
           BinaryValueStatus::Ok));
  REQUIRE((grid_value.element_oid == pg_oid::kInt4));
  REQUIRE((grid_value.dimensions == std::vector<int32_t>{2, 2}));
  REQUIRE((grid_value.elements.size() == 4));
}

struct NumericDecodeCase {
  const char* name;
  int16_t digit_count;
  int16_t weight;
  uint16_t sign;
  uint16_t scale;
  uint16_t digit;
  BinaryValueStatus status;
  const char* text;
};

const std::array<NumericDecodeCase, 5> kNumericDecodeCases = {{
    {"a numeric weight beyond the supported precision is malformed", 1, 32767, 0x0000, 0, 1,
     BinaryValueStatus::Malformed, nullptr},
    {"a numeric scale beyond the supported scale is malformed", 1, 0, 0x0000, 32767, 1,
     BinaryValueStatus::Malformed, nullptr},
    {"a numeric digit beyond base 10000 is malformed (9999)", 1, 0, 0x0000, 0, 9999,
     BinaryValueStatus::Ok, "9999"},
    {"a numeric digit beyond base 10000 is malformed (10000)", 1, 0, 0x0000, 0, 10000,
     BinaryValueStatus::Malformed, nullptr},
    {"a numeric digit beyond base 10000 is malformed (65535)", 1, 0, 0x0000, 0, 65535,
     BinaryValueStatus::Malformed, nullptr},
}};

TEST_CASE("numeric decoding rejects fields outside the supported base and precision",
          "[pgwire_binary_types]") {
  for (const NumericDecodeCase& row : kNumericDecodeCases) {
    INFO(row.name);
    const std::string payload =
        NumericPayload(row.digit_count, row.weight, row.sign, row.scale, {row.digit});
    CopyValue value;
    REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, payload, value) == row.status));
    if (row.text != nullptr) {
      REQUIRE((value.bytes == row.text));
    }
  }
}

TEST_CASE("a numeric with a large positive exponent decodes", "[pgwire_binary_types]") {
  const std::string payload = NumericPayload(1, 25, 0x0000, 0, {1});
  CopyValue value;
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, payload, value) == BinaryValueStatus::Ok));
  std::string expected(101, '0');
  expected.front() = '1';
  REQUIRE((value.bytes == expected));
}

TEST_CASE("a numeric with a large negative exponent decodes", "[pgwire_binary_types]") {
  const std::string payload = NumericPayload(1, -25, 0x0000, 100, {1});
  CopyValue value;
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, payload, value) == BinaryValueStatus::Ok));
  std::string expected = "0.";
  expected.append(99, '0');
  expected += "1";
  REQUIRE((value.bytes == expected));
}

TEST_CASE("a plain numeric decodes with its sign and scale", "[pgwire_binary_types]") {
  CopyValue value;
  const std::string positive = NumericPayload(3, 1, 0x0000, 4, {1, 2345, 6789});
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, positive, value) == BinaryValueStatus::Ok));
  REQUIRE((value.kind == CopyValue::Kind::Text));
  REQUIRE((value.bytes == "12345.6789"));

  const std::string negative = NumericPayload(3, 1, 0x4000, 4, {1, 2345, 6789});
  REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, negative, value) == BinaryValueStatus::Ok));
  REQUIRE((value.bytes == "-12345.6789"));
}

TEST_CASE("a type the binary format refuses is named", "[pgwire_binary_types]") {
  REQUIRE((BinaryTypeName(pg_oid::kText) == "text"));
  REQUIRE((BinaryTypeName(pg_oid::kVarchar) == "varchar"));
  REQUIRE((BinaryTypeName(pg_oid::kJsonb) == "jsonb"));
  REQUIRE((BinaryTypeName(1016) == "int8[]"));
  REQUIRE((BinaryTypeName(12345) == "12345"));
}

TEST_CASE("an oid keeps both spellings and its binary support in one record",
          "[pgwire_binary_types]") {
  const auto* const timestamptz = FindPgOidType(pg_oid::kTimestamptz);
  REQUIRE((timestamptz != nullptr));
  REQUIRE((std::string(PgTypeName(pg_oid::kTimestamptz)) == timestamptz->pg_name));
  REQUIRE((std::string(timestamptz->binary_name) == BinaryTypeName(pg_oid::kTimestamptz)));
  REQUIRE((timestamptz->supports_binary));

  const auto* const interval = FindPgOidType(pg_oid::kInterval);
  REQUIRE((interval != nullptr));
  REQUIRE((interval->binary_name != nullptr));
  REQUIRE_FALSE(interval->supports_binary);

  const auto* const timetz = FindPgOidType(pg_oid::kTimetz);
  REQUIRE((timetz != nullptr));
  REQUIRE((timetz->binary_name != nullptr));
  REQUIRE_FALSE(timetz->supports_binary);

  const auto* const oid = FindPgOidType(pg_oid::kOid);
  REQUIRE((oid != nullptr));
  REQUIRE((oid->binary_name == nullptr));
  REQUIRE_FALSE(oid->supports_binary);
  REQUIRE((BinaryTypeName(pg_oid::kOid) == "26"));

  REQUIRE((FindPgOidType(12345) == nullptr));
}

CopyValue::Kind TemporalDecodeKind(uint32_t oid) {
  switch (oid) {
    case pg_oid::kDate:
      return CopyValue::Kind::Date;
    case pg_oid::kTimestamp:
      return CopyValue::Kind::Timestamp;
    default:
      return CopyValue::Kind::TimestampTz;
  }
}

struct TemporalPoint {
  uint32_t oid;
  int64_t raw;
};

duckdb::Value TemporalValue(const TemporalPoint& point) {
  switch (point.oid) {
    case pg_oid::kDate:
      return duckdb::Value::DATE(duckdb::date_t(static_cast<int32_t>(point.raw)));
    case pg_oid::kTimestamp:
      return duckdb::Value::TIMESTAMP(duckdb::timestamp_t(point.raw));
    default:
      return duckdb::Value::TIMESTAMPTZ(duckdb::timestamp_tz_t(point.raw));
  }
}

struct TemporalDecodeCase {
  const char* name;
  std::vector<uint32_t> oids;
  std::vector<int64_t> raws;
  int64_t value_offset;
  BinaryValueStatus status;
  int64_t integer;
  bool integer_follows_raw;
  bool round_trips;
};

std::vector<TemporalDecodeCase> TemporalDecodeCases() {
  return {
      {"a date infinity keeps the binary sentinel",
       {pg_oid::kDate},
       {std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::min()},
       0,
       BinaryValueStatus::Ok,
       0,
       true,
       true},
      {"a timestamp infinity keeps the binary sentinel",
       {pg_oid::kTimestamp, pg_oid::kTimestamptz},
       {std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min()},
       0,
       BinaryValueStatus::Ok,
       0,
       true,
       true},
      {"a finite date and timestamp still count from the postgres epoch (date)",
       {pg_oid::kDate},
       {0},
       kPostgresEpochDays,
       BinaryValueStatus::Ok,
       kPostgresEpochDays,
       false,
       true},
      {"a finite date and timestamp still count from the postgres epoch (timestamp)",
       {pg_oid::kTimestamp},
       {0},
       kPostgresEpochMicros,
       BinaryValueStatus::Ok,
       kPostgresEpochMicros,
       false,
       true},
      {"a timestamp past the range fails instead of wrapping",
       {pg_oid::kTimestamp},
       {std::numeric_limits<int64_t>::max() - kPostgresEpochMicros + 1,
        std::numeric_limits<int64_t>::max() - 1},
       0,
       BinaryValueStatus::OutOfRange,
       0,
       false,
       false},
      {"a timestamp past the range fails instead of wrapping (timestamptz)",
       {pg_oid::kTimestamptz},
       {std::numeric_limits<int64_t>::max() - kPostgresEpochMicros + 1,
        std::numeric_limits<int64_t>::max() - 1},
       0,
       BinaryValueStatus::OutOfRange,
       0,
       false,
       false},
      {"a timestamp at the last legal value still decodes",
       {pg_oid::kTimestamp, pg_oid::kTimestamptz},
       {std::numeric_limits<int64_t>::max() - kPostgresEpochMicros},
       0,
       BinaryValueStatus::Ok,
       std::numeric_limits<int64_t>::max(),
       false,
       false},
      {"a date past the range fails instead of narrowing",
       {pg_oid::kDate},
       {static_cast<int64_t>(std::numeric_limits<int32_t>::max() - kPostgresEpochDays) + 1,
        std::numeric_limits<int32_t>::max() - 1},
       0,
       BinaryValueStatus::OutOfRange,
       0,
       false,
       false},
      {"a date at the last legal value still decodes",
       {pg_oid::kDate},
       {std::numeric_limits<int32_t>::max() - kPostgresEpochDays},
       0,
       BinaryValueStatus::Ok,
       std::numeric_limits<int32_t>::max(),
       false,
       false},
  };
}

void CheckTemporalDecode(const TemporalDecodeCase& row, const TemporalPoint& point) {
  std::string payload;
  if (point.oid == pg_oid::kDate) {
    AppendBigEndian32(payload, static_cast<uint32_t>(point.raw));
  } else {
    AppendBigEndian64(payload, static_cast<uint64_t>(point.raw));
  }
  const duckdb::Value value = TemporalValue({point.oid, point.raw + row.value_offset});
  if (row.round_trips) {
    REQUIRE((EncodeScalar(value, value.type()) == payload));
  }

  CopyValue decoded;
  REQUIRE((DecodeBinaryValue(point.oid, payload, decoded) == row.status));
  if (row.status != BinaryValueStatus::Ok) {
    return;
  }
  REQUIRE((decoded.kind == TemporalDecodeKind(point.oid)));
  REQUIRE((decoded.integer == (row.integer_follows_raw ? point.raw : row.integer)));
  if (row.round_trips) {
    REQUIRE((CopyValueToValue(decoded) == value));
  }
}

TEST_CASE("date and timestamp payloads decode at their boundaries", "[pgwire_binary_types]") {
  for (const TemporalDecodeCase& row : TemporalDecodeCases()) {
    INFO(row.name);
    for (const uint32_t oid : row.oids) {
      for (const int64_t raw : row.raws) {
        CheckTemporalDecode(row, {oid, raw});
      }
    }
  }
}

struct TemporalEncodeCase {
  const char* name;
  std::vector<uint32_t> oids;
  int64_t raw;
  BinaryValueStatus status;
  uint64_t encoded;
};

std::vector<TemporalEncodeCase> TemporalEncodeCases() {
  return {
      {"a timestamp below the range fails the encoding",
       {pg_oid::kTimestamp, pg_oid::kTimestamptz},
       std::numeric_limits<int64_t>::min() + 2,
       BinaryValueStatus::Malformed,
       0},
      {"a timestamp at the lowest legal value encodes",
       {pg_oid::kTimestamp},
       std::numeric_limits<int64_t>::min() + kPostgresEpochMicros + 1,
       BinaryValueStatus::Ok,
       static_cast<uint64_t>(std::numeric_limits<int64_t>::min() + 1)},
      {"a date below the range fails the encoding",
       {pg_oid::kDate},
       std::numeric_limits<int32_t>::min() + 2,
       BinaryValueStatus::Malformed,
       0},
      {"a date at the lowest legal value encodes",
       {pg_oid::kDate},
       std::numeric_limits<int32_t>::min() + kPostgresEpochDays + 1,
       BinaryValueStatus::Ok,
       static_cast<uint64_t>(std::numeric_limits<int32_t>::min() + 1)},
  };
}

void CheckTemporalEncode(const TemporalEncodeCase& row, uint32_t oid) {
  const duckdb::Value value = TemporalValue({oid, row.raw});
  std::string payload;
  REQUIRE((EncodeBinaryValue(value, value.type(), payload) == row.status));
  if (row.status == BinaryValueStatus::Malformed) {
    REQUIRE(payload.empty());
    return;
  }

  std::string expected;
  if (oid == pg_oid::kDate) {
    AppendBigEndian32(expected, static_cast<uint32_t>(row.encoded));
  } else {
    AppendBigEndian64(expected, row.encoded);
  }
  REQUIRE((payload == expected));
}

TEST_CASE("values below the temporal range fail the encoding instead of wrapping",
          "[pgwire_binary_types]") {
  for (const TemporalEncodeCase& row : TemporalEncodeCases()) {
    INFO(row.name);
    for (const uint32_t oid : row.oids) {
      CheckTemporalEncode(row, oid);
    }
  }
}

TEST_CASE("a negative infinity leaves as the postgres sentinel", "[pgwire_binary_types]") {
  std::string minus_infinity_date;
  AppendBigEndian32(minus_infinity_date,
                    static_cast<uint32_t>(std::numeric_limits<int32_t>::min()));
  std::string minus_infinity_timestamp;
  AppendBigEndian64(minus_infinity_timestamp,
                    static_cast<uint64_t>(std::numeric_limits<int64_t>::min()));

  const std::array<std::pair<duckdb::Value, std::vector<uint32_t>>, 7> cases = {{
      {duckdb::Value::DATE(duckdb::date_t::ninfinity()), {pg_oid::kDate}},
      {duckdb::Value::TIMESTAMP(duckdb::timestamp_t::ninfinity()), {pg_oid::kTimestamp}},
      {duckdb::Value::TIMESTAMPTZ(duckdb::timestamp_tz_t::ninfinity()), {pg_oid::kTimestamptz}},
      {duckdb::Value::TIMESTAMPSEC(duckdb::timestamp_sec_t::ninfinity()), {pg_oid::kTimestamp}},
      {duckdb::Value::TIMESTAMPMS(duckdb::timestamp_ms_t::ninfinity()), {pg_oid::kTimestamp}},
      {duckdb::Value::TIMESTAMPNS(duckdb::timestamp_ns_t::ninfinity()), {pg_oid::kTimestamp}},
      {duckdb::Value::TIMESTAMPTZNS(duckdb::timestamp_tz_ns_t::ninfinity()),
       {pg_oid::kTimestamptz}},
  }};
  for (const auto& [value, oids] : cases) {
    INFO(value.type().ToString());
    for (const uint32_t oid : oids) {
      INFO(oid);
      REQUIRE((EncodeScalar(value, value.type()) ==
               (oid == pg_oid::kDate ? minus_infinity_date : minus_infinity_timestamp)));
    }
  }

  std::string array_payload;
  AppendBigEndian32(array_payload, 1);
  AppendBigEndian32(array_payload, 0);
  AppendBigEndian32(array_payload, pg_oid::kDate);
  AppendBigEndian32(array_payload, 1);
  AppendBigEndian32(array_payload, 1);
  AppendBigEndian32(array_payload, 4);
  array_payload += minus_infinity_date;
  const duckdb::Value date_array = duckdb::Value::LIST(
      duckdb::LogicalType::DATE, {duckdb::Value::DATE(duckdb::date_t::ninfinity())});
  REQUIRE((EncodeScalar(date_array, date_array.type()) == array_payload));
}

TEST_CASE("a nanosecond timestamptz value encodes at its microsecond offset",
          "[pgwire_binary_types]") {
  const int64_t offset_micros = 789132896123456LL;
  const duckdb::Value exact =
      duckdb::Value::TIMESTAMPTZNS(duckdb::timestamp_tz_ns_t(offset_micros * 1000));
  std::string expected;
  AppendBigEndian64(expected, static_cast<uint64_t>(offset_micros - kPostgresEpochMicros));
  REQUIRE((EncodeScalar(exact, exact.type()) == expected));

  const duckdb::Value rounded =
      duckdb::Value::TIMESTAMPTZNS(duckdb::timestamp_tz_ns_t(offset_micros * 1000 + 789));
  std::string rounded_expected;
  AppendBigEndian64(rounded_expected,
                    static_cast<uint64_t>(offset_micros + 1 - kPostgresEpochMicros));
  REQUIRE((EncodeScalar(rounded, rounded.type()) == rounded_expected));

  const duckdb::Value negative = duckdb::Value::TIMESTAMPTZNS(duckdb::timestamp_tz_ns_t(-1500));
  std::string negative_expected;
  AppendBigEndian64(negative_expected, static_cast<uint64_t>(-2 - kPostgresEpochMicros));
  REQUIRE((EncodeScalar(negative, negative.type()) == negative_expected));
}

struct ArrayEncodeCase {
  const char* name;
  duckdb::LogicalType type;
  duckdb::Value value;
  std::vector<int32_t> dimensions;
  bool has_null;
  std::string elements;
};

std::vector<ArrayEncodeCase> ArrayEncodeCases() {
  const duckdb::LogicalType flat_type = duckdb::LogicalType::LIST(duckdb::LogicalType::INTEGER);
  const duckdb::LogicalType grid_type = duckdb::LogicalType::LIST(flat_type);

  std::string null_elements = Int4Element(1);
  AppendBigEndian32(null_elements, 0xFFFFFFFFU);
  null_elements += Int4Element(3);

  std::string grid_elements;
  for (const int32_t element : {1, 2, 3, 4}) {
    grid_elements += Int4Element(element);
  }

  const duckdb::Value fixed_row = duckdb::Value::ARRAY(
      duckdb::LogicalType::INTEGER, {duckdb::Value::INTEGER(1), duckdb::Value::INTEGER(2)});
  const duckdb::Value fixed = duckdb::Value::ARRAY(fixed_row.type(), {fixed_row, fixed_row});
  std::string fixed_elements;
  for (const int32_t element : {1, 2, 1, 2}) {
    fixed_elements += Int4Element(element);
  }

  std::string null_pair;
  AppendBigEndian32(null_pair, 0xFFFFFFFFU);
  AppendBigEndian32(null_pair, 0xFFFFFFFFU);

  return {
      {"a one-dimensional array keeps a NULL element in place",
       flat_type,
       duckdb::Value::LIST(duckdb::LogicalType::INTEGER,
                           {duckdb::Value::INTEGER(1), duckdb::Value(), duckdb::Value::INTEGER(3)}),
       {3},
       true,
       null_elements},
      {"a two-dimensional rectangular array keeps both dimensions",
       grid_type,
       duckdb::Value::LIST(
           flat_type,
           {duckdb::Value::LIST(duckdb::LogicalType::INTEGER,
                                {duckdb::Value::INTEGER(1), duckdb::Value::INTEGER(2)}),
            duckdb::Value::LIST(duckdb::LogicalType::INTEGER,
                                {duckdb::Value::INTEGER(3), duckdb::Value::INTEGER(4)})}),
       {2, 2},
       false,
       grid_elements},
      {"a fixed-size nested array declares the size its type pins",
       fixed.type(),
       fixed,
       {2, 2},
       false,
       fixed_elements},
      {"an empty array keeps the single dimension it produced before",
       grid_type,
       duckdb::Value::LIST(flat_type, duckdb::vector<duckdb::Value>{}),
       {0},
       false,
       std::string()},
      {"an array whose elements are all NULL keeps the leaf dimension",
       grid_type,
       duckdb::Value::LIST(flat_type, {duckdb::Value(), duckdb::Value()}),
       {2},
       true,
       null_pair},
  };
}

TEST_CASE("an array encodes its dimensions, null elements, and payload", "[pgwire_binary_types]") {
  for (const ArrayEncodeCase& row : ArrayEncodeCases()) {
    INFO(row.name);
    REQUIRE((EncodeScalar(row.value, row.type) ==
             ArrayPayload(row.dimensions, pg_oid::kInt4, row.has_null, row.elements)));
  }
}

struct ArrayEncodeReject {
  const char* name;
  duckdb::LogicalType type;
  duckdb::Value value;
};

std::vector<ArrayEncodeReject> ArrayEncodeRejects() {
  const duckdb::LogicalType flat_type = duckdb::LogicalType::LIST(duckdb::LogicalType::INTEGER);
  const duckdb::LogicalType grid_type = duckdb::LogicalType::LIST(flat_type);

  return {
      {"a NULL sub-array fails the encoding instead of shortening the dimensions", grid_type,
       duckdb::Value::LIST(flat_type, {duckdb::Value::LIST(duckdb::LogicalType::INTEGER,
                                                           {duckdb::Value::INTEGER(1)}),
                                       duckdb::Value()})},
      {"a ragged nested array fails the encoding", grid_type,
       duckdb::Value::LIST(
           flat_type,
           {duckdb::Value::LIST(duckdb::LogicalType::INTEGER, {duckdb::Value::INTEGER(1)}),
            duckdb::Value::LIST(duckdb::LogicalType::INTEGER,
                                {duckdb::Value::INTEGER(1), duckdb::Value::INTEGER(2)})})},
  };
}

TEST_CASE("an array with an unusable sub-array fails the encoding", "[pgwire_binary_types]") {
  for (const ArrayEncodeReject& row : ArrayEncodeRejects()) {
    INFO(row.name);
    std::string payload = "untouched";
    REQUIRE((EncodeBinaryValue(row.value, row.type, payload) == BinaryValueStatus::Malformed));
    REQUIRE(payload.empty());
  }
}

struct NumericEncodeCase {
  const char* name;
  size_t digits;
  BinaryValueStatus status;
};

const std::array<NumericEncodeCase, 2> kNumericEncodeCases = {{
    {"a BIGNUM at the integer digit bound still encodes", 1000, BinaryValueStatus::Ok},
    {"a BIGNUM beyond the integer digit bound fails the encoding", 1001,
     BinaryValueStatus::Malformed},
}};

TEST_CASE("a numeric outside the encoding bounds fails the encoding", "[pgwire_binary_types]") {
  for (const NumericEncodeCase& row : kNumericEncodeCases) {
    INFO(row.name);
    const std::string digits(row.digits, '9');
    const duckdb::Value value = duckdb::Value(digits).DefaultCastAs(duckdb::LogicalType::BIGNUM);
    std::string payload = "untouched";
    REQUIRE((EncodeBinaryValue(value, value.type(), payload) == row.status));
    if (row.status != BinaryValueStatus::Ok) {
      REQUIRE(payload.empty());
      continue;
    }
    CopyValue decoded;
    REQUIRE((DecodeBinaryValue(pg_oid::kNumeric, payload, decoded) == BinaryValueStatus::Ok));
    REQUIRE((decoded.bytes == digits));
  }
}

struct NestedArrayFixture {
  duckdb::LogicalType type;
  duckdb::Value value;
};

NestedArrayFixture NestedIntArray(size_t levels) {
  duckdb::LogicalType type = duckdb::LogicalType::INTEGER;
  for (size_t level = 0; level < levels; level++) {
    type = duckdb::LogicalType::LIST(type);
  }
  duckdb::Value value = duckdb::Value::INTEGER(7);
  for (size_t level = 0; level < levels; level++) {
    const duckdb::LogicalType& child_type = value.type();
    value = duckdb::Value::LIST(child_type, {value});
  }
  return {std::move(type), std::move(value)};
}

TEST_CASE("an array nested within the dimension limit keeps every level", "[pgwire_binary_types]") {
  for (size_t levels = 1; levels <= 6; levels++) {
    INFO("levels=" << levels);
    const NestedArrayFixture nested = NestedIntArray(levels);
    const std::vector<int32_t> dims(levels, 1);
    const std::string elements = Int4Element(7);
    const std::string payload = EncodeScalar(nested.value, nested.type);
    REQUIRE((payload == ArrayPayload(dims, pg_oid::kInt4, false, elements)));

    CopyValue decoded;
    REQUIRE((DecodeBinaryValue(1007, payload, decoded) == BinaryValueStatus::Ok));
    REQUIRE((decoded.dimensions == dims));
    REQUIRE((decoded.elements.size() == 1));
    REQUIRE((decoded.elements[0].integer == 7));
  }
}

TEST_CASE("an array nested past the dimension limit reports its own status",
          "[pgwire_binary_types]") {
  for (const size_t levels : {7U, 12U}) {
    INFO("levels=" << levels);
    const NestedArrayFixture nested = NestedIntArray(levels);
    std::string payload = "untouched";
    REQUIRE((EncodeBinaryValue(nested.value, nested.type, payload) == BinaryValueStatus::TooDeep));
    REQUIRE(payload.empty());
  }
}

TEST_CASE("an array nested far past the dimension limit is refused before the walk recurses",
          "[pgwire_binary_types]") {
  for (const size_t levels : {50U}) {
    INFO("levels=" << levels);
    const NestedArrayFixture nested = NestedIntArray(levels);
    std::string payload = "untouched";
    REQUIRE((EncodeBinaryValue(nested.value, nested.type, payload) == BinaryValueStatus::TooDeep));
    REQUIRE(payload.empty());
  }
}

struct IntegerEncodeCase {
  const char* name;
  duckdb::LogicalType type;
  duckdb::Value value;
  BinaryValueStatus status;
  uint64_t encoded;
};

std::vector<IntegerEncodeCase> IntegerEncodeCases() {
  const duckdb::LogicalType utinyint(duckdb::LogicalTypeId::UTINYINT);
  const duckdb::LogicalType usmallint(duckdb::LogicalTypeId::USMALLINT);
  return {
      {"an unsigned one byte value at zero encodes", utinyint, duckdb::Value::UTINYINT(0),
       BinaryValueStatus::Ok, 0},
      {"a signed one byte value round trips through two bytes", duckdb::LogicalType::TINYINT,
       duckdb::Value::TINYINT(-1), BinaryValueStatus::Ok,
       static_cast<uint64_t>(static_cast<uint16_t>(0xFFFFU))},
      {"a two byte value at its low end encodes", duckdb::LogicalType::SMALLINT,
       duckdb::Value::SMALLINT(std::numeric_limits<int16_t>::min()), BinaryValueStatus::Ok,
       static_cast<uint64_t>(static_cast<uint16_t>(0x8000U))},
      {"the largest two byte value encodes", duckdb::LogicalType::SMALLINT,
       duckdb::Value::SMALLINT(std::numeric_limits<int16_t>::max()), BinaryValueStatus::Ok,
       static_cast<uint64_t>(static_cast<uint16_t>(0x7FFFU))},
      {"an unsigned two byte value at the top encodes", utinyint,
       duckdb::Value::UTINYINT(std::numeric_limits<uint8_t>::max()), BinaryValueStatus::Ok, 255},
      {"the smallest four byte value encodes", duckdb::LogicalType::INTEGER,
       duckdb::Value::INTEGER(std::numeric_limits<int32_t>::min()), BinaryValueStatus::Ok,
       static_cast<uint64_t>(static_cast<uint32_t>(0x80000000U))},
      {"the largest four byte value encodes", duckdb::LogicalType::INTEGER,
       duckdb::Value::INTEGER(std::numeric_limits<int32_t>::max()), BinaryValueStatus::Ok,
       static_cast<uint64_t>(static_cast<uint32_t>(0x7FFFFFFFU))},
      {"an unsigned four byte value at the top encodes", usmallint,
       duckdb::Value::USMALLINT(std::numeric_limits<uint16_t>::max()), BinaryValueStatus::Ok,
       65535},
      {"the smallest eight byte value encodes", duckdb::LogicalType::BIGINT,
       duckdb::Value::BIGINT(std::numeric_limits<int64_t>::min()), BinaryValueStatus::Ok,
       static_cast<uint64_t>(std::numeric_limits<int64_t>::min())},
      {"the largest eight byte value encodes", duckdb::LogicalType::BIGINT,
       duckdb::Value::BIGINT(std::numeric_limits<int64_t>::max()), BinaryValueStatus::Ok,
       static_cast<uint64_t>(std::numeric_limits<int64_t>::max())},
  };
}

TEST_CASE("an integer is encoded at its width or refused", "[pgwire_binary_types]") {
  for (const IntegerEncodeCase& row : IntegerEncodeCases()) {
    INFO(row.name);
    std::string payload;
    REQUIRE((EncodeBinaryValue(row.value, row.type, payload) == row.status));
    if (row.status != BinaryValueStatus::Ok) {
      REQUIRE(payload.empty());
      continue;
    }
    const size_t width = payload.size();
    REQUIRE((width == 2 || width == 4 || width == 8));
    std::string expected;
    if (width == 2) {
      AppendBigEndian16(expected, static_cast<uint16_t>(row.encoded));
    } else if (width == 4) {
      AppendBigEndian32(expected, static_cast<uint32_t>(row.encoded));
    } else {
      AppendBigEndian64(expected, row.encoded);
    }
    REQUIRE((payload == expected));
  }
}

TEST_CASE("a time past the last microsecond of the day is refused", "[pgwire_binary_types]") {
  constexpr int64_t kLastMicros = 86399999999LL;
  const duckdb::LogicalType time_type = duckdb::LogicalType::TIME;

  std::string payload;
  REQUIRE((EncodeBinaryValue(duckdb::Value::TIME(duckdb::dtime_t(kLastMicros)), time_type,
                             payload) == BinaryValueStatus::Ok));
  std::string expected;
  AppendBigEndian64(expected, static_cast<uint64_t>(kLastMicros));
  REQUIRE((payload == expected));

  REQUIRE((EncodeBinaryValue(duckdb::Value::TIME(duckdb::dtime_t(0)), time_type, payload) ==
           BinaryValueStatus::Ok));

  const std::vector<int64_t> rejected = {kLastMicros + 1, std::numeric_limits<int64_t>::max(), -1};
  for (const int64_t micros : rejected) {
    INFO("micros=" << micros);
    payload = "untouched";
    REQUIRE((EncodeBinaryValue(duckdb::Value::TIME(duckdb::dtime_t(micros)), time_type, payload) ==
             BinaryValueStatus::ValueOutOfRange));
    REQUIRE(payload.empty());
  }
}

TEST_CASE("a nanosecond time is written at the microsecond bound", "[pgwire_binary_types]") {
  const duckdb::LogicalType time_ns_type(duckdb::LogicalTypeId::TIME_NS);
  constexpr int64_t kLastMicros = 86399999999LL;

  std::string payload;
  REQUIRE((EncodeBinaryValue(duckdb::Value::TIME_NS(duckdb::dtime_ns_t(0)), time_ns_type,
                             payload) == BinaryValueStatus::Ok));
  const std::string empty_time(8, '\0');
  REQUIRE((payload == empty_time));

  payload = "untouched";
  REQUIRE((EncodeBinaryValue(duckdb::Value::TIME_NS(duckdb::dtime_ns_t(kLastMicros * 1000 + 1000)),
                             time_ns_type, payload) == BinaryValueStatus::ValueOutOfRange));
  REQUIRE(payload.empty());
}

struct ArrayOidCase {
  uint32_t element_oid;
  uint32_t array_oid;
};

const std::array<ArrayOidCase, 22> kArrayOidCases = {{
    {pg_oid::kBool, 1000},        {pg_oid::kBytea, 1001},    {pg_oid::kName, 1003},
    {pg_oid::kInt2, 1005},        {pg_oid::kInt4, 1007},     {pg_oid::kText, 1009},
    {pg_oid::kBpchar, 1014},      {pg_oid::kVarchar, 1015},  {pg_oid::kInt8, 1016},
    {pg_oid::kFloat4, 1021},      {pg_oid::kFloat8, 1022},   {pg_oid::kOid, 1028},
    {pg_oid::kTimestamp, 1115},   {pg_oid::kDate, 1182},     {pg_oid::kTime, 1183},
    {pg_oid::kTimestamptz, 1185}, {pg_oid::kInterval, 1187}, {pg_oid::kNumeric, 1231},
    {pg_oid::kTimetz, 1270},      {pg_oid::kUuid, 2951},     {pg_oid::kJson, 199},
    {pg_oid::kJsonb, 3807},
}};

struct EncodableArrayElement {
  duckdb::LogicalType type;
  duckdb::Value value;
  uint32_t element_oid;
};

std::vector<EncodableArrayElement> EncodableArrayElements() {
  return {
      {duckdb::LogicalType::BOOLEAN, duckdb::Value::BOOLEAN(true), pg_oid::kBool},
      {duckdb::LogicalType::SMALLINT, duckdb::Value::SMALLINT(7), pg_oid::kInt2},
      {duckdb::LogicalType::INTEGER, duckdb::Value::INTEGER(7), pg_oid::kInt4},
      {duckdb::LogicalType::BIGINT, duckdb::Value::BIGINT(7), pg_oid::kInt8},
      {duckdb::LogicalType::FLOAT, duckdb::Value::FLOAT(1.5F), pg_oid::kFloat4},
      {duckdb::LogicalType::DOUBLE, duckdb::Value::DOUBLE(1.5), pg_oid::kFloat8},
      {duckdb::LogicalType::VARCHAR, duckdb::Value("a"), pg_oid::kVarchar},
      {duckdb::LogicalType::BLOB, duckdb::Value::BLOB(std::string(1, '\x01')), pg_oid::kBytea},
      {duckdb::LogicalType::DATE, duckdb::Value::DATE(duckdb::date_t(0)), pg_oid::kDate},
      {duckdb::LogicalType::TIME, duckdb::Value::TIME(duckdb::dtime_t(0)), pg_oid::kTime},
      {duckdb::LogicalType::TIMESTAMP, duckdb::Value::TIMESTAMP(duckdb::timestamp_t(0)),
       pg_oid::kTimestamp},
      {duckdb::LogicalType(duckdb::LogicalTypeId::TIMESTAMP_TZ),
       duckdb::Value::TIMESTAMPTZ(duckdb::timestamp_tz_t(0)), pg_oid::kTimestamptz},
      {duckdb::LogicalType(duckdb::LogicalTypeId::UUID),
       duckdb::Value::UUID("11111111-1111-1111-1111-111111111111"), pg_oid::kUuid},
  };
}

TEST_CASE("every postgres array oid resolves back to its element type", "[pgwire_binary_types]") {
  for (const ArrayOidCase& entry : kArrayOidCases) {
    REQUIRE((ArrayOidFor(entry.element_oid) == entry.array_oid));
    REQUIRE((ArrayElementOid(entry.array_oid) == entry.element_oid));
  }
}

TEST_CASE("an array oid names the same type as its element plus a suffix",
          "[pgwire_binary_types]") {
  for (const ArrayOidCase& entry : kArrayOidCases) {
    REQUIRE((BinaryTypeName(entry.array_oid) == BinaryTypeName(entry.element_oid) + "[]"));
    REQUIRE((SupportsBinaryType(entry.array_oid) == SupportsBinaryType(entry.element_oid)));
  }
}

TEST_CASE("an element type outside the table has no array oid", "[pgwire_binary_types]") {
  for (const uint32_t unknown : {0U, 1U, 12345U, 65535U}) {
    REQUIRE((ArrayOidFor(unknown) == 0));
    REQUIRE((ArrayElementOid(unknown) == 0));
    REQUIRE_FALSE(SupportsBinaryType(unknown));
  }
}

TEST_CASE("varchar and text keep the array oids postgres gives them", "[pgwire_binary_types]") {
  REQUIRE((ArrayOidFor(pg_oid::kVarchar) == 1015));
  REQUIRE((ArrayElementOid(1015) == pg_oid::kVarchar));
  REQUIRE((BinaryTypeName(1015) == "varchar[]"));
  REQUIRE(SupportsBinaryType(1015));

  REQUIRE((ArrayOidFor(pg_oid::kText) == 1009));
  REQUIRE((ArrayElementOid(1009) == pg_oid::kText));
  REQUIRE((BinaryTypeName(1009) == "text[]"));
}

TEST_CASE("a timetz array is described as timetz", "[pgwire_binary_types]") {
  const duckdb::LogicalType type =
      duckdb::LogicalType::LIST(duckdb::LogicalType(duckdb::LogicalTypeId::TIME_TZ));
  REQUIRE((MapLogicalType(type).oid == 1270));
  REQUIRE((ArrayElementOid(MapLogicalType(type).oid) == pg_oid::kTimetz));
  REQUIRE((BinaryTypeName(MapLogicalType(type).oid) == "timetz[]"));
}

TEST_CASE("a varchar array payload names the element oid its row description implies",
          "[pgwire_binary_types]") {
  const duckdb::LogicalType type = duckdb::LogicalType::LIST(duckdb::LogicalType::VARCHAR);
  const duckdb::Value value =
      duckdb::Value::LIST(duckdb::LogicalType::VARCHAR, {duckdb::Value("a"), duckdb::Value("b")});
  const uint32_t array_oid = MapLogicalType(type).oid;
  REQUIRE((array_oid == 1015));
  std::string elements;
  for (const std::string_view element : {"a", "b"}) {
    AppendBigEndian32(elements, static_cast<uint32_t>(element.size()));
    elements.append(element);
  }
  REQUIRE((EncodeScalar(value, type) ==
           ArrayPayload({2}, ArrayElementOid(array_oid), false, elements)));
}

TEST_CASE("an array payload names the element oid its row description implies",
          "[pgwire_binary_types]") {
  for (const EncodableArrayElement& element : EncodableArrayElements()) {
    const duckdb::LogicalType array_type = duckdb::LogicalType::LIST(element.type);
    const uint32_t array_oid = MapLogicalType(array_type).oid;
    REQUIRE((array_oid == ArrayOidFor(element.element_oid)));
    const uint32_t payload_element_oid = ArrayElementOid(array_oid);
    REQUIRE((payload_element_oid == element.element_oid));

    const duckdb::Value array = duckdb::Value::LIST(element.type, {element.value});
    const std::string payload = EncodeScalar(array, array_type);
    REQUIRE((payload.size() > 12));
    REQUIRE((ReadBigEndianUInt32(payload, 8) == payload_element_oid));
  }
}

}
