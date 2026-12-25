#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "pgwire/protocol.hpp"
#include "pgwire/values.hpp"

namespace hyleon::pgwire {

namespace pg_oid {
constexpr uint32_t BOOL = 16;
constexpr uint32_t BYTEA = 17;
constexpr uint32_t NAME = 19;
constexpr uint32_t INT8 = 20;
constexpr uint32_t INT2 = 21;
constexpr uint32_t INT4 = 23;
constexpr uint32_t TEXT = 25;
constexpr uint32_t OID = 26;
constexpr uint32_t JSON = 114;
constexpr uint32_t FLOAT4 = 700;
constexpr uint32_t FLOAT8 = 701;
constexpr uint32_t BPCHAR = 1042;
constexpr uint32_t VARCHAR = 1043;
constexpr uint32_t DATE = 1082;
constexpr uint32_t TIME = 1083;
constexpr uint32_t TIMESTAMP = 1114;
constexpr uint32_t TIMESTAMPTZ = 1184;
constexpr uint32_t INTERVAL = 1186;
constexpr uint32_t TIMETZ = 1266;
constexpr uint32_t NUMERIC = 1700;
constexpr uint32_t UUID = 2950;
constexpr uint32_t JSONB = 3802;
}

struct PgType {
  uint32_t oid = pg_oid::TEXT;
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
