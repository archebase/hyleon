#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace hyleon::types::detail {

using duckdb::FlatVector;
using duckdb::idx_t;
using duckdb::InvalidInputException;
using duckdb::PhysicalType;
using duckdb::UnifiedVectorFormat;
using duckdb::Vector;

template <class T>
std::span<const T> Values(const UnifiedVectorFormat& format, idx_t count) {
  return {UnifiedVectorFormat::GetData<T>(format), static_cast<size_t>(count)};
}

template <class T>
std::span<T> MutableValues(Vector& vector, idx_t count) {
  return {FlatVector::GetDataMutable<T>(vector), static_cast<size_t>(count)};
}

inline int64_t IntegerAt(const Vector& vector, const UnifiedVectorFormat& format, idx_t index,
                         const char* name) {
  switch (vector.GetType().InternalType()) {
    case PhysicalType::INT8:
      return Values<int8_t>(format, vector.size())[index];
    case PhysicalType::INT16:
      return Values<int16_t>(format, vector.size())[index];
    case PhysicalType::INT32:
      return Values<int32_t>(format, vector.size())[index];
    case PhysicalType::INT64:
      return Values<int64_t>(format, vector.size())[index];
    default:
      throw InvalidInputException("%s must be a list of big integers", name);
  }
}

}  // namespace hyleon::types::detail
