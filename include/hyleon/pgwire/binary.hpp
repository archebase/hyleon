#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "duckdb.hpp"
#include "duckdb/common/typedefs.hpp"

#include "hyleon/pgwire/copy.hpp"

namespace hyleon::pgwire {

uint16_t ReadBigEndianUInt16(std::string_view bytes, size_t offset);
uint32_t ReadBigEndianUInt32(std::string_view bytes, size_t offset);
uint64_t ReadBigEndianUInt64(std::string_view bytes, size_t offset);

void AppendBigEndian16(std::string& out, uint16_t value);
void AppendBigEndian32(std::string& out, uint32_t value);
void AppendBigEndian64(std::string& out, uint64_t value);

const duckdb::LogicalType& ArrayChildType(const duckdb::LogicalType& type);
const duckdb::LogicalType& ArrayElementType(const duckdb::LogicalType& type);

const duckdb::vector<duckdb::Value>& ArrayElements(const duckdb::Value& value);

constexpr int64_t kPostgresEpochDays = 10957;
constexpr int64_t kPostgresEpochMicros = 946684800000000LL;

inline constexpr size_t kMaxDecodedArrayElements = kCopyMaxDataSize / sizeof(CopyValue);

bool SupportsBinaryType(uint32_t type_oid);

bool SupportsBinaryLogicalType(const duckdb::LogicalType& type);

std::string BinaryTypeName(uint32_t type_oid);

bool RejectUnsupportedBinaryColumn(const std::string& column, CopyError& error);

enum class BinaryValueStatus : uint8_t {
  Ok,
  Truncated,
  Malformed,
  InvalidSign,
  UnsupportedType,
  OutOfRange,
  TooDeep,
  ValueOutOfRange,
};

BinaryValueStatus EncodeBinaryValue(const duckdb::Value& value, const duckdb::LogicalType& type,
                                    std::string& out);

BinaryValueStatus DecodeBinaryValue(uint32_t type_oid, std::string_view payload, CopyValue& value);

duckdb::Value CopyValueToValue(const CopyValue& value, const duckdb::LogicalType& declared);
duckdb::Value CopyValueToValue(const CopyValue& value);

}
