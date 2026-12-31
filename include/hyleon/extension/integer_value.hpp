#pragma once

#include <cstdint>
#include <limits>
#include <optional>

#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types/value.hpp"

namespace hyleon::extension {

using duckdb::LogicalTypeId;
using duckdb::NumericCast;
using duckdb::Value;

[[nodiscard]] inline std::optional<int64_t> TryReadIntegerValue(const Value& value) {
  if (value.IsNull()) {
    return std::nullopt;
  }
  switch (value.type().id()) {
    case LogicalTypeId::TINYINT:
      return value.GetValue<int8_t>();
    case LogicalTypeId::SMALLINT:
      return value.GetValue<int16_t>();
    case LogicalTypeId::INTEGER:
      return value.GetValue<int32_t>();
    case LogicalTypeId::BIGINT:
      return value.GetValue<int64_t>();
    case LogicalTypeId::UTINYINT:
      return NumericCast<int64_t>(value.GetValue<uint8_t>());
    case LogicalTypeId::USMALLINT:
      return NumericCast<int64_t>(value.GetValue<uint16_t>());
    case LogicalTypeId::UINTEGER:
      return NumericCast<int64_t>(value.GetValue<uint32_t>());
    case LogicalTypeId::UBIGINT: {
      const auto unsigned_value = value.GetValue<uint64_t>();
      if (unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return std::nullopt;
      }
      return static_cast<int64_t>(unsigned_value);
    }
    default:
      return std::nullopt;
  }
}

[[nodiscard]] inline std::optional<uint64_t> TryReadUnsignedIntegerValue(const Value& value) {
  if (value.IsNull()) {
    return std::nullopt;
  }
  const auto read_signed = [](auto signed_value) -> std::optional<uint64_t> {
    if (signed_value < 0) {
      return std::nullopt;
    }
    return NumericCast<uint64_t>(signed_value);
  };
  switch (value.type().id()) {
    case LogicalTypeId::TINYINT:
      return read_signed(value.GetValue<int8_t>());
    case LogicalTypeId::SMALLINT:
      return read_signed(value.GetValue<int16_t>());
    case LogicalTypeId::INTEGER:
      return read_signed(value.GetValue<int32_t>());
    case LogicalTypeId::BIGINT:
      return read_signed(value.GetValue<int64_t>());
    case LogicalTypeId::UTINYINT:
      return value.GetValue<uint8_t>();
    case LogicalTypeId::USMALLINT:
      return value.GetValue<uint16_t>();
    case LogicalTypeId::UINTEGER:
      return value.GetValue<uint32_t>();
    case LogicalTypeId::UBIGINT:
      return value.GetValue<uint64_t>();
    default:
      return std::nullopt;
  }
}

}
