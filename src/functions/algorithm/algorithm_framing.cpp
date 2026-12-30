#include "duckdb/hyleon/functions/algorithm/algorithm_framing.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

#include "hyleon/common/bytes/little_endian.hpp"
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::algorithm {
namespace {

constexpr std::array<char, 4> kFrameMagic = {'S', 'K', 'A', '1'};
constexpr size_t kFrameMagicSize = kFrameMagic.size();

constexpr uint64_t kMinRowBytes = 4;

class FrameReader : public LittleEndianByteCursor {
public:
  explicit FrameReader(std::string_view data) : LittleEndianByteCursor(data, "algorithm frame") {}
};

AlgorithmFieldType FieldTypeOf(uint8_t raw) {
  switch (raw) {
    case 1:
      return AlgorithmFieldType::INT64;
    case 2:
      return AlgorithmFieldType::DOUBLE;
    case 3:
      return AlgorithmFieldType::STRING;
    case 4:
      return AlgorithmFieldType::BLOB;
    case 5:
      return AlgorithmFieldType::BOOLEAN;
    default:
      throw InvalidInputException(
          "algorithm frame carries field type %u, which this reader does not "
          "know (1 i64, 2 f64, 3 string, 4 blob, 5 bool)",
          static_cast<unsigned>(raw));
  }
}

uint64_t MinimumRowBytes(AlgorithmFieldType type) {
  switch (type) {
    case AlgorithmFieldType::INT64:
    case AlgorithmFieldType::DOUBLE:
      return 8;
    case AlgorithmFieldType::STRING:
    case AlgorithmFieldType::BLOB:
      return kMinRowBytes;
    default:
      return 1;
  }
}

void CheckRowCount(const AlgorithmField& field, uint64_t rows, uint64_t limit) {
  if (rows > limit) {
    throw InvalidInputException(
        "algorithm frame field '%s' claims %llu rows, more than the %llu rows with room here",
        field.name, rows, limit);
  }
}

void CheckRowBytes(const AlgorithmField& field, uint64_t row, uint64_t row_bytes) {
  if (row_bytes > kAlgorithmMaxRowBytes) {
    throw InvalidInputException(
        "algorithm frame field '%s' row %llu is %llu bytes, more than the %u a row may carry",
        field.name, row, row_bytes, kAlgorithmMaxRowBytes);
  }
}

idx_t SizeOfField(const AlgorithmField& field) {
  switch (field.type) {
    case AlgorithmFieldType::INT64:
      return field.integers.size();
    case AlgorithmFieldType::DOUBLE:
      return field.doubles.size();
    case AlgorithmFieldType::STRING:
    case AlgorithmFieldType::BLOB:
      return field.strings.size();
    default:
      return field.booleans.size();
  }
}

void EncodeField(string& out, const AlgorithmField& field, size_t max_row_bytes) {
  if (field.name.empty()) {
    throw InvalidInputException("algorithm frame carries a field without a name");
  }
  if (field.name.size() > kAlgorithmMaxNameBytes) {
    throw InvalidInputException("algorithm frame field name '%s' is longer than %u bytes",
                                field.name.substr(0, kAlgorithmMaxNameBytes),
                                kAlgorithmMaxNameBytes);
  }
  WriteU16(out, static_cast<uint16_t>(field.name.size()));
  out.append(field.name);
  out.push_back(static_cast<char>(static_cast<uint8_t>(field.type)));
  const auto rows = static_cast<uint64_t>(SizeOfField(field));
  WriteU64(out, rows);
  switch (field.type) {
    case AlgorithmFieldType::INT64:
      for (const auto value : field.integers) {
        WriteU64(out, static_cast<uint64_t>(value));
      }
      break;
    case AlgorithmFieldType::DOUBLE: {
      for (const auto value : field.doubles) {
        WriteF64(out, value);
      }
      break;
    }
    case AlgorithmFieldType::STRING:
    case AlgorithmFieldType::BLOB:
      for (const auto& value : field.strings) {
        const auto row_bytes = value.size();
        if (row_bytes > max_row_bytes) {
          throw InvalidInputException(
              "algorithm frame field '%s' carries a row of %llu bytes, more than the %llu a u32 "
              "length can name",
              field.name, static_cast<uint64_t>(row_bytes), static_cast<uint64_t>(max_row_bytes));
        }
        WriteU32(out, static_cast<uint32_t>(row_bytes));
        out.append(value);
      }
      break;
    default:
      for (const auto value : field.booleans) {
        out.push_back(static_cast<char>(value != 0 ? 1 : 0));
      }
      break;
  }
}

AlgorithmField DecodeField(FrameReader& reader) {
  AlgorithmField field;
  const auto name_length = reader.U16();
  if (name_length == 0) {
    throw InvalidInputException("algorithm frame carries a field without a name");
  }
  if (name_length > kAlgorithmMaxNameBytes) {
    throw InvalidInputException("algorithm frame field name is %u bytes, at most %u fit",
                                static_cast<unsigned>(name_length), kAlgorithmMaxNameBytes);
  }
  field.name = string(reader.Take(name_length));
  field.type = FieldTypeOf(reader.U8());
  const auto rows = reader.U64();
  const auto width = MinimumRowBytes(field.type);
  CheckRowCount(field, rows, reader.Remaining() / width);
  CheckRowCount(field, rows, kAlgorithmMaxRowBytes / width);
  switch (field.type) {
    case AlgorithmFieldType::INT64:
      field.integers.reserve(rows);
      for (uint64_t row = 0; row < rows; row++) {
        field.integers.push_back(static_cast<int64_t>(reader.U64()));
      }
      break;
    case AlgorithmFieldType::DOUBLE:
      field.doubles.reserve(rows);
      for (uint64_t row = 0; row < rows; row++) {
        field.doubles.push_back(ReadF64(reader.Take(8), 0));
      }
      break;
    case AlgorithmFieldType::STRING:
    case AlgorithmFieldType::BLOB:
      field.strings.reserve(rows);
      for (uint64_t row = 0; row < rows; row++) {
        const auto length = reader.U32();
        CheckRowBytes(field, row, length);
        field.strings.emplace_back(reader.Take(length));
      }
      break;
    default:
      field.booleans.reserve(rows);
      for (uint64_t row = 0; row < rows; row++) {
        const auto value = reader.U8();
        if (value > 1) {
          throw InvalidInputException("algorithm frame field '%s' row %llu carries bool %u",
                                      field.name, row, value);
        }
        field.booleans.push_back(value);
      }
      break;
  }
  return field;
}

}

namespace {

template <class T>
uint64_t FrameRowLimit() {
  return static_cast<uint64_t>(std::numeric_limits<T>::max());
}

}

idx_t AlgorithmFrame::RowCount() const {
  if (fields.empty()) {
    return 0;
  }
  const auto rows = static_cast<uint64_t>(SizeOfField(fields.front()));
  const auto limit = FrameRowLimit<idx_t>();
  if (rows > limit) {
    throw InvalidInputException(
        "algorithm frame field '%s' carries %llu rows, more than the %llu this build indexes",
        fields.front().name, rows, limit);
  }
  return static_cast<idx_t>(rows);
}

const AlgorithmField* AlgorithmFrame::Find(const string& name) const {
  for (const auto& field : fields) {
    if (field.name == name) {
      return &field;
    }
  }
  return nullptr;
}

AlgorithmField& AlgorithmFrame::Add(const string& name, AlgorithmFieldType type) {
  AlgorithmField field;
  field.name = name;
  field.type = type;
  fields.push_back(std::move(field));
  return fields.back();
}

string EncodeAlgorithmMessage(const AlgorithmMessage& message) {
  return EncodeAlgorithmMessage(message, kAlgorithmMaxRowBytes);
}

string EncodeAlgorithmMessage(const AlgorithmMessage& message, uint32_t max_row_bytes) {
  const auto& frame = message.frame;
  if (message.params.size() > kAlgorithmMaxParamsBytes) {
    throw InvalidInputException("algorithm params are %llu bytes, at most %u fit",
                                static_cast<uint64_t>(message.params.size()),
                                kAlgorithmMaxParamsBytes);
  }
  if (frame.fields.size() > kAlgorithmMaxFields) {
    throw InvalidInputException("algorithm frame carries %llu fields, at most %u fit",
                                static_cast<uint64_t>(frame.fields.size()), kAlgorithmMaxFields);
  }
  const auto rows = frame.RowCount();
  for (const auto& field : frame.fields) {
    if (SizeOfField(field) != rows) {
      throw InvalidInputException(
          "algorithm frame field '%s' carries %llu rows while the frame carries %llu", field.name,
          static_cast<uint64_t>(SizeOfField(field)), static_cast<uint64_t>(rows));
    }
  }
  string out(kFrameMagic.data(), kFrameMagicSize);
  WriteLenPrefixedBytes(out, message.params, "algorithm message params bytes");
  WriteU32Count(out, frame.fields.size(), "algorithm message fields");
  for (const auto& field : frame.fields) {
    EncodeField(out, field, max_row_bytes);
  }
  return out;
}

AlgorithmMessage DecodeAlgorithmMessage(std::string_view bytes) {
  FrameReader reader(bytes);
  const auto magic = reader.Take(kFrameMagicSize);
  if (!HasPrefix(magic, std::string_view(kFrameMagic.data(), kFrameMagicSize))) {
    throw InvalidInputException("algorithm message does not start with the SKA1 magic");
  }
  AlgorithmMessage message;
  const auto params_length = reader.U32();
  if (params_length > kAlgorithmMaxParamsBytes) {
    throw InvalidInputException("algorithm message claims %u params bytes, at most %u fit",
                                params_length, kAlgorithmMaxParamsBytes);
  }
  message.params = string(reader.Take(params_length));
  const auto field_count = reader.U32();
  if (field_count > kAlgorithmMaxFields) {
    throw InvalidInputException("algorithm frame claims %u fields, at most %u fit", field_count,
                                kAlgorithmMaxFields);
  }
  auto& frame = message.frame;
  frame.fields.reserve(field_count);
  idx_t rows = 0;
  for (uint32_t index = 0; index < field_count; index++) {
    auto field = DecodeField(reader);
    const auto field_rows = SizeOfField(field);
    if (index == 0) {
      rows = field_rows;
    } else if (field_rows != rows) {
      throw InvalidInputException(
          "algorithm frame field '%s' carries %llu rows while the frame carries %llu", field.name,
          static_cast<uint64_t>(field_rows), static_cast<uint64_t>(rows));
    }
    frame.fields.push_back(std::move(field));
  }
  if (reader.Remaining() != 0) {
    throw InvalidInputException("algorithm frame carries %llu bytes after its last field",
                                static_cast<uint64_t>(reader.Remaining()));
  }
  return message;
}

}
