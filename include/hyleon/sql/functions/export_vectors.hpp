#pragma once

#include <cstdint>
#include <span>

#include "duckdb.hpp"
#include "duckdb/common/types/validity_mask.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

namespace hyleon::sql {

using duckdb::DataChunk;
using duckdb::idx_t;
using duckdb::InternalException;
using duckdb::list_entry_t;
using duckdb::ListVector;
using duckdb::optional_ptr;
using duckdb::PhysicalType;
using duckdb::string_t;
using duckdb::UnifiedVectorFormat;
using duckdb::Vector;

class ExportColumn {
public:
  ExportColumn(DataChunk& chunk, idx_t column) : ExportColumn(chunk.data[column]) {}

  [[nodiscard]] bool Valid(idx_t row) const {
    return format_.validity.RowIsValid(format_.sel->get_index(row));
  }

  [[nodiscard]] int64_t Integer(idx_t row) const {
    return Number<int64_t>(row);
  }

  [[nodiscard]] double AsDouble(idx_t row) const {
    switch (format_.physical_type) {
      case PhysicalType::DOUBLE:
        return Number<double>(row);
      case PhysicalType::FLOAT:
        return static_cast<double>(Number<float>(row));
      case PhysicalType::INT8:
        return static_cast<double>(Number<int8_t>(row));
      case PhysicalType::INT16:
        return static_cast<double>(Number<int16_t>(row));
      case PhysicalType::INT32:
        return static_cast<double>(Number<int32_t>(row));
      case PhysicalType::INT64:
        return static_cast<double>(Number<int64_t>(row));
      case PhysicalType::UINT8:
        return static_cast<double>(Number<uint8_t>(row));
      case PhysicalType::UINT16:
        return static_cast<double>(Number<uint16_t>(row));
      case PhysicalType::UINT32:
        return static_cast<double>(Number<uint32_t>(row));
      case PhysicalType::UINT64:
        return static_cast<double>(Number<uint64_t>(row));
      default:
        throw InternalException("the export cannot read this physical type as a number");
    }
  }

  template <class T>
  [[nodiscard]] T Number(idx_t row) const {
    return *Cell<T>(row);
  }

  [[nodiscard]] string_t Text(idx_t row) const {
    return *Cell<string_t>(row);
  }

  [[nodiscard]] list_entry_t Entry(idx_t row) const {
    if (!Valid(row)) {
      return {};
    }
    return *Cell<list_entry_t>(row);
  }

  [[nodiscard]] ExportColumn Child() const {
    if (!child_source_) {
      throw InternalException("the export read a child column of a column without children");
    }
    return ExportColumn(*child_source_);
  }

private:
  template <class T>
  [[nodiscard]] const T* Cell(idx_t row) const {
    const std::span<const T> cells(UnifiedVectorFormat::GetData<T>(format_), capacity_);
    return &cells[format_.sel->get_index(row)];
  }

  explicit ExportColumn(const Vector& vector) : capacity_(vector.size()) {
    vector.ToUnifiedFormat(format_);
    if (vector.GetType().InternalType() == PhysicalType::LIST) {
      child_source_ = &ListVector::GetChild(vector);
    }
  }

  UnifiedVectorFormat format_;
  idx_t capacity_ = 0;
  optional_ptr<const Vector> child_source_;
};

}
