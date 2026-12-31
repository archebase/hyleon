#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"

namespace hyleon::sql {

using duckdb::vector;
using std::string;

enum class AlgorithmFieldType : uint8_t {
  INT64 = 1,
  DOUBLE = 2,
  STRING = 3,
  BLOB = 4,
  BOOLEAN = 5
};

struct AlgorithmField {
  string name;
  AlgorithmFieldType type = AlgorithmFieldType::STRING;
  vector<int64_t> integers;
  vector<double> doubles;
  vector<string> strings;
  vector<uint8_t> booleans;
};

struct AlgorithmFrame {
  vector<AlgorithmField> fields;

  [[nodiscard]] idx_t RowCount() const;
  [[nodiscard]] const AlgorithmField* Find(const string& name) const;
  AlgorithmField& Add(const string& name, AlgorithmFieldType type);
};

struct AlgorithmMessage {
  string params;
  AlgorithmFrame frame;
};

constexpr uint32_t kAlgorithmMaxParamsBytes = 1024 * 1024;
constexpr uint32_t kAlgorithmMaxFields = 4096;
constexpr uint32_t kAlgorithmMaxNameBytes = 4096;
constexpr uint32_t kAlgorithmMaxRowBytes = 1024 * 1024;

string EncodeAlgorithmMessage(const AlgorithmMessage& message);
string EncodeAlgorithmMessage(const AlgorithmMessage& message, uint32_t max_row_bytes);

AlgorithmMessage DecodeAlgorithmMessage(std::string_view bytes);

}
