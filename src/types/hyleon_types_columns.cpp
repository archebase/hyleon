#include "hyleon/types/hyleon_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

using namespace ::duckdb;
namespace hyleon::types {

namespace {

template <class T>
std::span<const T> Values(const UnifiedVectorFormat& format, idx_t count) {
  return {UnifiedVectorFormat::GetData<T>(format), static_cast<size_t>(count)};
}

template <class T>
std::span<T> MutableValues(Vector& vector, idx_t count) {
  return {FlatVector::GetDataMutable<T>(vector), static_cast<size_t>(count)};
}

template <class T>
std::span<const T> SpreadValues(const UnifiedVectorFormat& format, idx_t count) {
  return Values<T>(format, count);
}

int64_t IntegerAt(const Vector& vector, const UnifiedVectorFormat& format, idx_t index,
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

void RequirePhysicalType(const Vector& vector, PhysicalType type, const char* expected) {
  if (vector.GetType().InternalType() != type) {
    throw InvalidInputException("a %s column is required, %s given", expected,
                                vector.GetType().ToString());
  }
}

}

ColumnReader::ColumnReader(const Vector& vector) : rows_(vector.size()) {
  vector.ToUnifiedFormat(format_);
}

bool ColumnReader::IsNull(idx_t row) const {
  return !format_.validity.RowIsValid(Index(row));
}

idx_t ColumnReader::Index(idx_t row) const {
  return format_.sel->get_index(row);
}

DoubleColumnReader::DoubleColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::DOUBLE, "DOUBLE");
}

double DoubleColumnReader::Get(idx_t row) const {
  return SpreadValues<double>(format_, rows_)[Index(row)];
}

IntegerColumnReader::IntegerColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::INT32, "INTEGER");
}

int32_t IntegerColumnReader::Get(idx_t row) const {
  return SpreadValues<int32_t>(format_, rows_)[Index(row)];
}

BigIntColumnReader::BigIntColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::INT64, "BIGINT");
}

int64_t BigIntColumnReader::Get(idx_t row) const {
  return SpreadValues<int64_t>(format_, rows_)[Index(row)];
}

StringColumnReader::StringColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::VARCHAR, "VARCHAR");
}

std::string_view StringColumnReader::Get(idx_t row) const {
  if (IsNull(row)) {
    return {};
  }
  const auto& value = SpreadValues<string_t>(format_, rows_)[Index(row)];
  return {value.GetData(), value.GetSize()};
}

BooleanColumnReader::BooleanColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::BOOL, "BOOLEAN");
}

bool BooleanColumnReader::Get(idx_t row) const {
  return SpreadValues<bool>(format_, rows_)[Index(row)];
}

DoubleListColumnReader::DoubleListColumnReader(const Vector& vector, const char* name,
                                               double null_value)
    : ColumnReader(vector), name_(name), null_value_(null_value) {
  if (vector.GetType().id() != LogicalTypeId::LIST ||
      ListType::GetChildType(vector.GetType()).InternalType() != PhysicalType::DOUBLE) {
    throw InvalidInputException("%s must be a list of doubles", name_);
  }
  const auto& child = ListVector::GetChild(vector);
  child.ToUnifiedFormat(child_format_);
  child_count_ = child.size();
  values_span_ = SpreadValues<double>(child_format_, child_count_);
  entries_span_ = SpreadValues<list_entry_t>(format_, rows_);
}

std::span<const double> DoubleListColumnReader::Get(idx_t row) {
  RequireNotNull(IsNull(row), name_);
  const auto entry = entries_span_[Index(row)];
  buffer_.resize(static_cast<size_t>(entry.length));
  for (idx_t offset = 0; offset < entry.length; offset++) {
    const auto child_index = child_format_.sel->get_index(entry.offset + offset);
    buffer_[offset] =
        child_format_.validity.RowIsValid(child_index) ? values_span_[child_index] : null_value_;
  }
  return buffer_;
}

vector<int64_t> ReadBigIntList(const DataChunk& chunk, idx_t column, idx_t row, const char* name) {
  const auto& list_vector = chunk.data[column];
  if (list_vector.GetType().id() != LogicalTypeId::LIST) {
    throw InvalidInputException("%s must be a list of big integers", name);
  }
  UnifiedVectorFormat format;
  list_vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  RequireNotNull(!format.validity.RowIsValid(index), name);
  const auto entry = Values<list_entry_t>(format, list_vector.size())[index];
  const auto& child = ListVector::GetChild(list_vector);
  UnifiedVectorFormat child_format;
  child.ToUnifiedFormat(child_format);
  vector<int64_t> result;
  result.reserve(static_cast<size_t>(entry.length));
  for (idx_t offset = 0; offset < entry.length; offset++) {
    const auto child_index = child_format.sel->get_index(entry.offset + offset);
    if (!child_format.validity.RowIsValid(child_index)) {
      throw InvalidInputException("%s must not contain NULL values", name);
    }
    result.push_back(IntegerAt(child, child_format, child_index, name));
  }
  return result;
}

void WriteBlob(Vector& result, idx_t row, const char* data, idx_t size) {
  const auto* bytes = data != nullptr ? data : "";
  MutableValues<string_t>(result, row + 1)[row] =
      StringVector::AddStringOrBlob(result, bytes, size);
}

idx_t WriteStructListRow(Vector& result, idx_t row) {
  const auto offset = ListVector::GetListSize(result);
  ListVector::Reserve(result, offset + 1);
  FlatVector::ValidityMutable(result).SetValid(row);
  auto& entries = StructVector::GetEntries(ListVector::GetChildMutable(result));
  for (auto& entry : entries) {
    if (entry.size() > offset) {
      FlatVector::ValidityMutable(entry).SetValid(offset);
    }
  }
  return offset;
}

void WriteStructListTail(Vector& result, idx_t row, idx_t offset, idx_t count) {
  ListVector::SetListSize(result, offset + count);
  std::span<list_entry_t>(FlatVector::GetDataMutable<list_entry_t>(result), row + 1)[row] = {offset,
                                                                                             count};
}

Value BlobValue(const char* data, idx_t size) {
  const auto* bytes = data != nullptr ? data : "";
  return Value::BLOB(const_data_ptr_cast(bytes), size);
}

Value BlobValue(const string& bytes) {
  return BlobValue(bytes.data(), bytes.size());
}

}