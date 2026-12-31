#include "pgwire/binary.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/connection.hpp>
#include <fstream>
#include <ios>
#include <istream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/string_util.hpp"
#include "pgwire/copy.hpp"

#include <array>
#include "pgwire/errors.hpp"

namespace hyleon::pgwire {

namespace {

constexpr int32_t kBinaryFlagHasOids = 0x00010000;
constexpr size_t kBinaryBatchRows = 256;

bool RejectBinary(CopyError& error, std::string message) {
  return RejectCopy(error, sqlstate::BAD_COPY_FILE_FORMAT, std::move(message));
}

enum class ReadStatus : uint8_t { Ok, EndOfFile, IoError };

bool RejectRead(CopyError& error, ReadStatus status) {
  if (status == ReadStatus::IoError) {
    return RejectCopy(error, sqlstate::IO_ERROR, std::string(kCopyReadFailedMessage));
  }
  return RejectBinary(error, "unexpected EOF in COPY data");
}

bool DecodeCopyBinaryField(const CopyTargetColumn& column, std::string_view payload,
                           CopyValue& value, CopyError& error) {
  switch (DecodeBinaryValue(column.type_oid, payload, value)) {
    case BinaryValueStatus::Ok:
      return true;
    case BinaryValueStatus::Truncated:
    case BinaryValueStatus::Malformed:
      return RejectBinary(error, "invalid " + std::string(BinaryTypeName(column.type_oid)) +
                                     " size in binary COPY data");
    case BinaryValueStatus::InvalidSign:
      return RejectBinary(error, "invalid numeric sign in binary COPY data");
    case BinaryValueStatus::UnsupportedType:
      return RejectUnsupportedBinaryColumn(column.name, error);
    case BinaryValueStatus::TooDeep:
    case BinaryValueStatus::ValueOutOfRange:
      return RejectBinary(error, "field with type ID " + std::to_string(column.type_oid) +
                                     " does not match its declared type");
    case BinaryValueStatus::OutOfRange:
      return RejectCopy(error, sqlstate::DATETIME_FIELD_OVERFLOW,
                        "the time value of column \"" + column.name +
                            "\" is outside the range this server can represent");
  }
  return false;
}

class BinaryRecordReader {
public:
  BinaryRecordReader(std::istream& in, const std::vector<CopyTargetColumn>& columns)
      : in_(&in), columns_(columns) {}

  enum class Status : uint8_t { Row, End, Error };

  Status Next(std::vector<CopyValue>& row, CopyError& error) {
    row.clear();
    if (finished_) {
      return Status::End;
    }
    if (!started_) {
      if (!ReadHeader(error)) {
        return Status::Error;
      }
      started_ = true;
    }
    uint16_t raw_count = 0;
    if (!ReadUInt16(raw_count, error)) {
      return Status::Error;
    }
    const auto count = static_cast<int16_t>(raw_count);
    if (count == -1) {
      std::array<char, 1> trailing{};
      const ReadStatus status = ReadExact(trailing.data(), trailing.size());
      if (status == ReadStatus::Ok) {
        RejectBinary(error, "received copy data after EOF marker");
        return Status::Error;
      }
      if (status == ReadStatus::IoError) {
        RejectRead(error, status);
        return Status::Error;
      }
      finished_ = true;
      return Status::End;
    }
    if (static_cast<size_t>(count) != columns_.size()) {
      RejectBinary(error, "row field count is " + std::to_string(count) + ", expected " +
                              std::to_string(columns_.size()));
      return Status::Error;
    }
    row.resize(columns_.size());
    for (size_t i = 0; i < columns_.size(); i++) {
      uint32_t raw_length = 0;
      if (!ReadUInt32(raw_length, error)) {
        return Status::Error;
      }
      const auto length = static_cast<int32_t>(raw_length);
      if (length == -1) {
        row[i].kind = CopyValue::Kind::Null;
        continue;
      }
      if (length < 0) {
        RejectBinary(error, "invalid field size");
        return Status::Error;
      }
      if (static_cast<size_t>(length) > kCopyMaxDataSize) {
        RejectBinary(error, CopyDataTooLargeMessage("field"));
        return Status::Error;
      }
      std::string payload;
      if (!ReadPayload(static_cast<size_t>(length), payload, error)) {
        return Status::Error;
      }
      if (!DecodeCopyBinaryField(columns_[i], payload, row[i], error)) {
        return Status::Error;
      }
    }
    return Status::Row;
  }

private:
  ReadStatus ReadExact(void* out, size_t size) {
    errno = 0;
    in_->read(static_cast<char*>(out), static_cast<std::streamsize>(size));
    const int read_error = errno;
    if (static_cast<size_t>(in_->gcount()) == size) {
      return ReadStatus::Ok;
    }
    // libc++ reports a directory read as EOF plus failbit, not badbit. errno is
    // the only portable way to tell that read failure apart from a real end of
    // file.
    if (in_->bad() || read_error != 0) {
      return ReadStatus::IoError;
    }
    return ReadStatus::EndOfFile;
  }

  bool ReadUInt16(uint16_t& out, CopyError& error) {
    std::array<char, sizeof(out)> bytes{};
    const ReadStatus status = ReadExact(bytes.data(), bytes.size());
    if (status != ReadStatus::Ok) {
      return RejectRead(error, status);
    }
    out = ReadBigEndianUInt16(std::string_view(bytes.data(), bytes.size()), 0);
    return true;
  }

  bool ReadUInt32(uint32_t& out, CopyError& error) {
    std::array<char, sizeof(out)> bytes{};
    const ReadStatus status = ReadExact(bytes.data(), bytes.size());
    if (status != ReadStatus::Ok) {
      return RejectRead(error, status);
    }
    out = ReadBigEndianUInt32(std::string_view(bytes.data(), bytes.size()), 0);
    return true;
  }

  bool ReadPayload(size_t length, std::string& payload, CopyError& error) {
    static constexpr size_t kBlock = static_cast<size_t>(1) << 20U;
    while (length > 0) {
      const size_t block = length < kBlock ? length : kBlock;
      const size_t offset = payload.size();
      payload.resize(offset + block);
      const ReadStatus status = ReadExact(&payload[offset], block);
      if (status != ReadStatus::Ok) {
        return RejectRead(error, status);
      }
      length -= block;
    }
    return true;
  }

  bool ReadHeader(CopyError& error) {
    std::array<char, kCopyBinarySignature.size()> signature{};
    const ReadStatus status = ReadExact(signature.data(), signature.size());
    if (status != ReadStatus::Ok) {
      return RejectRead(error, status);
    }
    if (std::string_view(signature.data(), signature.size()) != kCopyBinarySignature) {
      return RejectBinary(error, "COPY file signature not recognized");
    }
    uint32_t flags = 0;
    if (!ReadUInt32(flags, error)) {
      return false;
    }
    if ((flags & static_cast<uint32_t>(kBinaryFlagHasOids)) != 0) {
      return RejectBinary(error, "invalid COPY file header (WITH OIDS)");
    }
    if ((flags & 0xFFFF0000) != 0) {
      return RejectBinary(error, "unrecognized critical flags in COPY file header");
    }
    uint32_t extension = 0;
    if (!ReadUInt32(extension, error)) {
      return false;
    }
    if (static_cast<size_t>(extension) > kCopyMaxDataSize) {
      return RejectBinary(error, CopyDataTooLargeMessage("file header extension"));
    }
    std::array<char, 4096> skipped{};
    auto remaining = static_cast<size_t>(extension);
    while (remaining > 0) {
      const size_t block = remaining < skipped.size() ? remaining : skipped.size();
      const ReadStatus status = ReadExact(skipped.data(), block);
      if (status != ReadStatus::Ok) {
        return RejectRead(error, status);
      }
      remaining -= block;
    }
    return true;
  }

  std::istream* in_;
  std::vector<CopyTargetColumn> columns_;
  bool started_ = false;
  bool finished_ = false;
};

}

bool CopyInWriter::LoadBinary(duckdb::Connection& connection, CopyError& error) {
  std::ifstream source(raw_.Path().c_str(), std::ios::binary);
  if (!source.is_open()) {
    return RejectCopyReadBack(error);
  }
  return LoadRowsInTransaction(
      connection,
      [&]() -> bool {
        BinaryRecordReader reader(source, columns_);
        std::vector<std::vector<CopyValue>> batch;
        batch.reserve(kBinaryBatchRows);
        uint64_t rows = 0;
        for (;;) {
          std::vector<CopyValue> row;
          const BinaryRecordReader::Status status = reader.Next(row, error);
          if (status == BinaryRecordReader::Status::Error) {
            return false;
          }
          if (status == BinaryRecordReader::Status::End) {
            break;
          }
          batch.push_back(std::move(row));
          rows++;
          if (batch.size() == kBinaryBatchRows) {
            if (!InsertBatch(connection, batch, error)) {
              return false;
            }
            batch.clear();
          }
        }
        if (!batch.empty() && !InsertBatch(connection, batch, error)) {
          return false;
        }
        rows_ = rows;
        return true;
      },
      error);
}

bool CopyInWriter::InsertBatch(duckdb::Connection& connection,
                               const std::vector<std::vector<CopyValue>>& rows, CopyError& error) {
  const std::string& sql = InsertStatement(rows.size());
  if (insert_handle_ == nullptr) {
    insert_handle_ = connection.Prepare(sql);
  }
  if (Failed(insert_handle_.get())) {
    ReportFailure(DescribeFailure(insert_handle_.get()), error);
    return false;
  }
  duckdb::vector<duckdb::Value> values;
  values.reserve(rows.size() * columns_.size());
  for (const auto& row : rows) {
    for (size_t column = 0; column < columns_.size(); column++) {
      values.push_back(CopyValueToValue(row[column], columns_[column].type));
    }
  }
  auto result = insert_handle_->Execute(values);
  if (Failed(result.get())) {
    ReportFailure(DescribeFailure(result.get()), error);
    return false;
  }
  return true;
}

const std::string& CopyInWriter::InsertStatement(size_t rows) {
  if (insert_statement_rows_ == rows) {
    return insert_statement_;
  }
  std::string sql = "INSERT INTO " + statement_.source;
  if (!statement_.columns.empty()) {
    sql += " (" +
           duckdb::StringUtil::Join(statement_.columns, ", ",
                                    [](const std::string& column) { return column; }) +
           ")";
  }
  sql += " VALUES ";
  for (size_t row = 0; row < rows; row++) {
    sql += row == 0 ? "(" : ", (";
    for (size_t column = 0; column < columns_.size(); column++) {
      if (column > 0) {
        sql += ", ";
      }
      sql += '$';
      sql += std::to_string(row * columns_.size() + column + 1);
    }
    sql += ")";
  }
  insert_statement_ = std::move(sql);
  insert_statement_rows_ = rows;
  insert_handle_.reset();
  return insert_statement_;
}

}
