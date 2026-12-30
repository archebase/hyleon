#include "duckdb/hyleon/functions/mcap/mcap_row_writer.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/validity_mask.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"

namespace duckdb::hyleon::functions::mcap {

namespace {

constexpr idx_t kStartingListCapacity = 64;

}

McapRowWriter::McapRowWriter(DataChunk& output) : output_(&output) {}

void McapRowWriter::SetRow(idx_t row) {
  if (row >= output_->GetCapacity()) {
    throw InternalException("mcap: a row writer wrote row %llu into a chunk of %llu rows", row,
                            output_->GetCapacity());
  }
  row_ = row;
  column_ = 0;
}

void McapRowWriter::SetColumn(idx_t column) {
  column_ = column;
}

void McapRowWriter::SetVector(Vector& vector) {
  next_ = &vector;
}

void McapRowWriter::Append(string_t value) {
  auto& vector = TakeVector();
  const std::span<string_t> cells(FlatVector::GetDataMutable<string_t>(vector), vector.size());
  cells[row_] = StringVector::AddStringOrBlob(vector, value);
}

void McapRowWriter::Append(const std::string& value) {
  Append(value.data(), value.size());
}

void McapRowWriter::Append(std::string_view value) {
  Append(value.data(), value.size());
}

void McapRowWriter::Append(const char* value) {
  Append(value, std::char_traits<char>::length(value));
}

void McapRowWriter::Append(const char* value, idx_t size) {
  auto& vector = TakeVector();
  const std::span<string_t> cells(FlatVector::GetDataMutable<string_t>(vector), vector.size());
  cells[row_] = StringVector::AddStringOrBlob(vector, value, size);
}

void McapRowWriter::Append(int32_t value) {
  Write(value);
}

void McapRowWriter::Append(int64_t value) {
  Write(value);
}

void McapRowWriter::Append(double value) {
  Write(value);
}

void McapRowWriter::Append(bool value) {
  Write(value);
}

void McapRowWriter::AppendNull() {
  FlatVector::SetNull(TakeVector(), row_, true);
}

idx_t McapRowWriter::RowCapacity() const {
  return output_->GetCapacity();
}

Vector& McapRowWriter::NextVector() {
  return TakeVector();
}

Vector& McapRowWriter::TakeVector() {
  auto& vector = next_ != nullptr ? *next_ : output_->data[column_];
  next_ = nullptr;
  column_++;
  return vector;
}

void McapRowWriter::AppendList(std::span<const double> values) {
  auto& vector = TakeVector();
  const auto offset = ReserveListChild(vector, static_cast<idx_t>(values.size()));
  const std::span<double> data(
      FlatVector::GetDataMutable<double>(ListVector::GetChildMutable(vector)),
      ListVector::GetListCapacity(vector));
  for (idx_t index = 0; index < values.size(); index++) {
    data[offset + index] = values[index];
  }
  const std::span<list_entry_t> entries(FlatVector::GetDataMutable<list_entry_t>(vector),
                                        vector.size());
  entries[row_] = {offset, static_cast<uint64_t>(values.size())};
}

void McapRowWriter::AppendList(std::span<const int64_t> values) {
  auto& vector = TakeVector();
  const auto offset = ReserveListChild(vector, static_cast<idx_t>(values.size()));
  const std::span<int64_t> data(
      FlatVector::GetDataMutable<int64_t>(ListVector::GetChildMutable(vector)),
      ListVector::GetListCapacity(vector));
  for (idx_t index = 0; index < values.size(); index++) {
    data[offset + index] = values[index];
  }
  const std::span<list_entry_t> entries(FlatVector::GetDataMutable<list_entry_t>(vector),
                                        vector.size());
  entries[row_] = {offset, static_cast<uint64_t>(values.size())};
}

void McapRowWriter::Finish(idx_t count) {
  if (count > output_->GetCapacity()) {
    throw InternalException("mcap: a row writer finished %llu rows in a chunk of %llu rows", count,
                            output_->GetCapacity());
  }
  output_->SetChildCardinality(count);
  row_ = 0;
  column_ = 0;
  next_ = nullptr;
}

template <class T>
void McapRowWriter::Write(T value) {
  auto& vector = TakeVector();
  const std::span<T> cells(FlatVector::GetDataMutable<T>(vector), vector.size());
  cells[row_] = value;
}

idx_t McapRowWriter::ReserveListChild(Vector& vector, idx_t length) {
  const auto held = ListVector::GetListSize(vector);
  const auto required = held + length;
  if (required > ListVector::GetListCapacity(vector)) {
    auto capacity = ListVector::GetListCapacity(vector);
    if (capacity == 0) {
      capacity = kStartingListCapacity;
    }
    while (capacity < required) {
      capacity *= 2;
    }
    ListVector::Reserve(vector, capacity);
  }
  ListVector::SetListSize(vector, required);
  return held;
}

}
