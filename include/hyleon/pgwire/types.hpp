#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/values.hpp"

namespace hyleon::pgwire {

namespace pg_oid {
constexpr uint32_t kBool = 16;
constexpr uint32_t kBytea = 17;
constexpr uint32_t kName = 19;
constexpr uint32_t kInt8 = 20;
constexpr uint32_t kInt2 = 21;
constexpr uint32_t kInt4 = 23;
constexpr uint32_t kText = 25;
constexpr uint32_t kOid = 26;
constexpr uint32_t kJson = 114;
constexpr uint32_t kFloat4 = 700;
constexpr uint32_t kFloat8 = 701;
constexpr uint32_t kBpchar = 1042;
constexpr uint32_t kVarchar = 1043;
constexpr uint32_t kDate = 1082;
constexpr uint32_t kTime = 1083;
constexpr uint32_t kTimestamp = 1114;
constexpr uint32_t kTimestamptz = 1184;
constexpr uint32_t kInterval = 1186;
constexpr uint32_t kTimetz = 1266;
constexpr uint32_t kNumeric = 1700;
constexpr uint32_t kUuid = 2950;
constexpr uint32_t kJsonb = 3802;
}

struct PgType {
  uint32_t oid = pg_oid::kText;
  int16_t size = -1;
  int32_t modifier = -1;
};

struct PgOidType {
  uint32_t oid;
  bool supports_binary;
  const char* pg_name;
  const char* binary_name;
};

const PgOidType* FindPgOidType(uint32_t oid);

uint32_t ArrayOidFor(uint32_t element_oid);

uint32_t ArrayElementOid(uint32_t array_oid);

PgType MapLogicalType(const duckdb::LogicalType& type);

std::string_view PgTypeName(uint32_t oid);

FieldDescription MakeFieldDescription(const std::string& name, const duckdb::LogicalType& type);

std::string RenderValueText(const ResultStream& stream, const duckdb::LogicalType& type,
                            CellRef cell, duckdb::ClientContext& context, int extra_float_digits);

bool AppendValueText(Buffer& out, const ResultStream& stream, const duckdb::LogicalType& type,
                     CellRef cell, duckdb::ClientContext& context, int extra_float_digits,
                     std::string& error);

bool AppendValueBinary(Buffer& out, const ResultStream& stream, const duckdb::LogicalType& type,
                       CellRef cell, std::string& error);

}
