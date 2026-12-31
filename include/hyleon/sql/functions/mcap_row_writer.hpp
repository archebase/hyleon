#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/vector.hpp"

namespace hyleon::sql {

using duckdb::DataChunk;
using duckdb::idx_t;
using duckdb::string_t;
using duckdb::Vector;

class McapRowWriter {
public:
  explicit McapRowWriter(DataChunk& output);

  void SetRow(idx_t row);
  void SetColumn(idx_t column);
  void SetVector(Vector& vector);

  void Append(string_t value);
  void Append(const std::string& value);
  void Append(const char* value);
  void Append(const char* value, idx_t size);
  void Append(std::string_view value);
  void Append(int32_t value);
  void Append(int64_t value);
  void Append(double value);
  void Append(bool value);
  void AppendNull();
  void AppendList(std::span<const double> values);
  void AppendList(std::span<const int64_t> values);

  Vector& NextVector();
  static idx_t ReserveListChild(Vector& vector, idx_t length);
  [[nodiscard]] idx_t Row() const {
    return row_;
  }
  [[nodiscard]] idx_t RowCapacity() const;
  [[nodiscard]] idx_t Column() const {
    return column_;
  }
  DataChunk& Output() {
    return *output_;
  }

  void Finish(idx_t count);

  template <class VALUES>
  void AppendList(const VALUES& values) {
    AppendList(std::span<const typename VALUES::value_type>(values.data(),
                                                            static_cast<size_t>(values.size())));
  }

private:
  template <class T>
  void Write(T value);
  Vector& TakeVector();

  DataChunk* output_;
  Vector* next_ = nullptr;
  idx_t row_ = 0;
  idx_t column_ = 0;
};

}
