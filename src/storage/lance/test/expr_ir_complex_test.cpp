#include "catch.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::bytes;

namespace {

using duckdb::LogicalType;
using duckdb::Value;
using ::duckdb::hyleon::operators::lance::TryEncodeLanceExprIRLiteral;
using ::hyleon::common::bytes::WriteF32;
using ::hyleon::common::bytes::WriteI64;
using ::hyleon::common::bytes::WriteLenPrefixedBytes;
using ::hyleon::common::bytes::WriteU8;

constexpr uint8_t kTagLiteral = 2;
constexpr uint8_t kTagCast = 3;

constexpr uint8_t kLitNull = 0;
constexpr uint8_t kLitI64 = 2;
constexpr uint8_t kLitF32 = 4;
constexpr uint8_t kLitString = 6;
constexpr uint8_t kLitList = 10;
constexpr uint8_t kLitArray = 11;
constexpr uint8_t kLitStruct = 12;
constexpr uint8_t kLitMap = 13;

constexpr uint8_t kTypeInt64 = 5;
constexpr uint8_t kTypeFloat32 = 10;
constexpr uint8_t kTypeVarchar = 12;
constexpr uint8_t kTypeList = 16;
constexpr uint8_t kTypeArray = 17;
constexpr uint8_t kTypeStruct = 18;
constexpr uint8_t kTypeMap = 19;

void PushString(std::string& out, const std::string& value) {
  WriteU8(out, kLitString);
  WriteLenPrefixedBytes(out, value);
}

void PushNull(std::string& out) {
  WriteU8(out, kLitNull);
}

void PushI64(std::string& out, int64_t value) {
  WriteU8(out, kLitI64);
  WriteI64(out, value);
}

void PushF32(std::string& out, float value) {
  WriteU8(out, kLitF32);
  WriteF32(out, value);
}

void PushListType(std::string& out, uint8_t child_type) {
  WriteU8(out, kTypeList);
  WriteU8(out, child_type);
}

LogicalType MakeStructType(duckdb::child_list_t<LogicalType> fields) {
  return LogicalType::STRUCT(std::move(fields));
}

std::string EncodedLiteral(const Value& value) {
  std::string ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(value, ir));
  return ir;
}

}

TEST_CASE("A VARCHAR list literal encodes its type, elements, and nulls",
          "[lance_expr_ir_complex]") {
  const Value list =
      Value::LIST(LogicalType::VARCHAR, {Value("a"), Value(LogicalType::VARCHAR), Value("c")});
  std::string expected;
  WriteU8(expected, kTagLiteral);
  WriteU8(expected, kLitList);
  PushListType(expected, kTypeVarchar);
  WriteU32(expected, 3);
  PushString(expected, "a");
  PushNull(expected);
  PushString(expected, "c");
  REQUIRE((EncodedLiteral(list) == expected));

  const Value empty = Value::LIST(LogicalType::BIGINT, {});
  std::string empty_expected;
  WriteU8(empty_expected, kTagLiteral);
  WriteU8(empty_expected, kLitList);
  PushListType(empty_expected, kTypeInt64);
  WriteU32(empty_expected, 0);
  REQUIRE((EncodedLiteral(empty) == empty_expected));
}

TEST_CASE("A FLOAT array literal encodes its size and elements", "[lance_expr_ir_complex]") {
  const Value array = Value::ARRAY(LogicalType::FLOAT, {Value::FLOAT(1.0F), Value::FLOAT(2.5F)});
  std::string expected;
  WriteU8(expected, kTagLiteral);
  WriteU8(expected, kLitArray);
  WriteU8(expected, kTypeArray);
  WriteU8(expected, kTypeFloat32);
  WriteU32(expected, 2);
  WriteU32(expected, 2);
  PushF32(expected, 1.0F);
  PushF32(expected, 2.5F);
  REQUIRE((EncodedLiteral(array) == expected));
}

TEST_CASE("A struct literal encodes field names, types, and nulls", "[lance_expr_ir_complex]") {
  duckdb::child_list_t<LogicalType> struct_fields;
  struct_fields.emplace_back("name", LogicalType::VARCHAR);
  struct_fields.emplace_back("n", LogicalType::BIGINT);
  const LogicalType struct_type = MakeStructType(std::move(struct_fields));
  const Value value = Value::STRUCT(struct_type, {Value("x"), Value(LogicalType::BIGINT)});
  std::string expected;
  WriteU8(expected, kTagLiteral);
  WriteU8(expected, kLitStruct);
  WriteU8(expected, kTypeStruct);
  WriteU32(expected, 2);
  WriteLenPrefixedBytes(expected, "name");
  WriteU8(expected, kTypeVarchar);
  WriteLenPrefixedBytes(expected, "n");
  WriteU8(expected, kTypeInt64);
  WriteU32(expected, 2);
  PushString(expected, "x");
  PushNull(expected);
  REQUIRE((EncodedLiteral(value) == expected));

  const LogicalType empty_type = LogicalType::STRUCT(duckdb::child_list_t<LogicalType>{});
  const Value empty = Value::STRUCT(empty_type, std::vector<Value>{});
  std::string empty_expected;
  WriteU8(empty_expected, kTagLiteral);
  WriteU8(empty_expected, kLitStruct);
  WriteU8(empty_expected, kTypeStruct);
  WriteU32(empty_expected, 0);
  WriteU32(empty_expected, 0);
  REQUIRE((EncodedLiteral(empty) == empty_expected));
}

TEST_CASE("A map literal encodes entries in key then value order", "[lance_expr_ir_complex]") {
  const Value map = Value::MAP(LogicalType::VARCHAR, LogicalType::BIGINT, {Value("a"), Value("b")},
                               {Value::BIGINT(1), Value(LogicalType::BIGINT)});
  std::string expected;
  WriteU8(expected, kTagLiteral);
  WriteU8(expected, kLitMap);
  WriteU8(expected, kTypeMap);
  WriteU8(expected, kTypeVarchar);
  WriteU8(expected, kTypeInt64);
  WriteU32(expected, 2);
  PushString(expected, "a");
  PushI64(expected, 1);
  PushString(expected, "b");
  PushNull(expected);
  REQUIRE((EncodedLiteral(map) == expected));

  const Value empty = Value::MAP(LogicalType::VARCHAR, LogicalType::BIGINT, std::vector<Value>{},
                                 std::vector<Value>{});
  std::string empty_expected;
  WriteU8(empty_expected, kTagLiteral);
  WriteU8(empty_expected, kLitMap);
  WriteU8(empty_expected, kTypeMap);
  WriteU8(empty_expected, kTypeVarchar);
  WriteU8(empty_expected, kTypeInt64);
  WriteU32(empty_expected, 0);
  REQUIRE((EncodedLiteral(empty) == empty_expected));
}

TEST_CASE("Cast hints encode complex target types", "[lance_expr_ir_complex]") {
  std::string child_ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(Value::BIGINT(7), child_ir));

  const LogicalType list_type = LogicalType::LIST(LogicalType::VARCHAR);
  std::string list_ir;
  REQUIRE(TryEncodeLanceExprIRCast(child_ir, list_type, list_ir));
  std::string list_expected;
  WriteU8(list_expected, kTagCast);
  PushListType(list_expected, kTypeVarchar);
  WriteLenPrefixedBytes(list_expected, child_ir);
  REQUIRE((list_ir == list_expected));

  const LogicalType array_type = LogicalType::ARRAY(LogicalType::FLOAT, 4);
  std::string array_ir;
  REQUIRE(TryEncodeLanceExprIRCast(child_ir, array_type, array_ir));
  std::string array_expected;
  WriteU8(array_expected, kTagCast);
  WriteU8(array_expected, kTypeArray);
  WriteU8(array_expected, kTypeFloat32);
  WriteU32(array_expected, 4);
  WriteLenPrefixedBytes(array_expected, child_ir);
  REQUIRE((array_ir == array_expected));

  duckdb::child_list_t<LogicalType> struct_fields;
  struct_fields.emplace_back("name", LogicalType::VARCHAR);
  struct_fields.emplace_back("n", LogicalType::BIGINT);
  const LogicalType struct_type = MakeStructType(std::move(struct_fields));
  std::string struct_ir;
  REQUIRE(TryEncodeLanceExprIRCast(child_ir, struct_type, struct_ir));
  std::string struct_expected;
  WriteU8(struct_expected, kTagCast);
  WriteU8(struct_expected, kTypeStruct);
  WriteU32(struct_expected, 2);
  WriteLenPrefixedBytes(struct_expected, "name");
  WriteU8(struct_expected, kTypeVarchar);
  WriteLenPrefixedBytes(struct_expected, "n");
  WriteU8(struct_expected, kTypeInt64);
  WriteLenPrefixedBytes(struct_expected, child_ir);
  REQUIRE((struct_ir == struct_expected));

  const LogicalType map_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::BIGINT);
  std::string map_ir;
  REQUIRE(TryEncodeLanceExprIRCast(child_ir, map_type, map_ir));
  std::string map_expected;
  WriteU8(map_expected, kTagCast);
  WriteU8(map_expected, kTypeMap);
  WriteU8(map_expected, kTypeVarchar);
  WriteU8(map_expected, kTypeInt64);
  WriteLenPrefixedBytes(map_expected, child_ir);
  REQUIRE((map_ir == map_expected));
}

TEST_CASE("Complex literal and type nesting depth is bounded", "[lance_expr_ir_complex]") {
  std::string child_ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(Value::BIGINT(7), child_ir));

  LogicalType nested_type = LogicalType::BIGINT;
  for (uint32_t i = 0; i < 300; i++) {
    nested_type = LogicalType::LIST(nested_type);
  }
  std::string refused_cast;
  REQUIRE_FALSE(TryEncodeLanceExprIRCast(child_ir, nested_type, refused_cast));

  Value nested_value = Value::LIST(LogicalType::BIGINT, {});
  for (uint32_t i = 0; i < 300; i++) {
    nested_value = Value::LIST(nested_value.type(), {nested_value});
  }
  std::string refused_literal;
  REQUIRE_FALSE(TryEncodeLanceExprIRLiteral(nested_value, refused_literal));
}

TEST_CASE("Encoded complex values are not empty", "[lance_expr_ir_complex]") {
  std::string ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(Value::LIST(LogicalType::VARCHAR, {Value("x")}), ir));
  REQUIRE_FALSE(ir.empty());
}

TEST_CASE("Binary operator names map to the one wire tag table", "[lance_expr_ir_complex]") {
  const std::array<std::pair<const char*, uint8_t>, 8> expected = {{
      {"+", 1},
      {"add", 1},
      {"-", 2},
      {"subtract", 2},
      {"*", 3},
      {"multiply", 3},
      {"/", 4},
      {"divide", 4},
  }};
  for (const auto& [name, tag] : expected) {
    uint8_t op = 0;
    REQUIRE(TryEncodeLanceExprIRBinaryOp(name, op));
    REQUIRE((op == tag));
  }
  const std::array<std::pair<const char*, uint8_t>, 4> folded = {
      {{"ADD", 1}, {"Subtract", 2}, {"MULTIPLY", 3}, {"Divide", 4}}};
  for (const auto& [name, tag] : folded) {
    uint8_t op = 0;
    REQUIRE(TryEncodeLanceExprIRBinaryOp(name, op));
    REQUIRE((op == tag));
  }
  for (const char* const not_an_operator : {"%", "concat", "mod", ""}) {
    uint8_t op = 0;
    REQUIRE_FALSE(TryEncodeLanceExprIRBinaryOp(not_an_operator, op));
  }
}
