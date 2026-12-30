#pragma once

#include "duckdb/common/typedefs.hpp"

#include "hyleon/pgwire/binary.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace hyleon::pgwire {

class ProtocolError : public std::runtime_error {
public:
  explicit ProtocolError(const std::string& message) : std::runtime_error(message) {}
};

bool FitsWireCount(size_t count);
bool FitsWireLength(size_t length);
[[noreturn]] void ThrowWireCountExceeded(std::string_view what, size_t count);
std::string WireLengthExceeded(std::string_view what, size_t length);

class Buffer {
public:
  Buffer() = default;
  explicit Buffer(std::string_view data) : data_(data) {}

  std::string& Data() {
    return data_;
  }
  [[nodiscard]] const std::string& Data() const {
    return data_;
  }
  [[nodiscard]] size_t Size() const {
    return data_.size();
  }
  void Clear() {
    data_.clear();
    read_pos_ = 0;
  }

  void WriteByte(char value) {
    data_.push_back(value);
  }
  void WriteInt16(int16_t value) {
    AppendBigEndian16(data_, static_cast<uint16_t>(value));
  }
  void WriteInt32(int32_t value) {
    AppendBigEndian32(data_, static_cast<uint32_t>(value));
  }
  void WriteInt16Count(size_t count) {
    if (!FitsWireCount(count)) {
      ThrowWireCountExceeded("field count", count);
    }
    WriteInt16(static_cast<int16_t>(count));
  }
  void WriteInt32Length(size_t length) {
    if (!FitsWireLength(length)) {
      throw ProtocolError(WireLengthExceeded("field length", length));
    }
    WriteInt32(static_cast<int32_t>(length));
  }
  void WriteCString(std::string_view value) {
    data_.append(value);
    data_.push_back('\0');
  }
  void WriteRaw(std::string_view value) {
    data_.append(value);
  }

  [[nodiscard]] bool Empty() const {
    return read_pos_ >= data_.size();
  }
  [[nodiscard]] size_t Remaining() const {
    return data_.size() - read_pos_;
  }
  char ReadByte() {
    Require(1);
    return data_[read_pos_++];
  }
  int16_t ReadInt16() {
    Require(2);
    const auto value = static_cast<int16_t>(ReadBigEndianUInt16(View(read_pos_, 2), 0));
    read_pos_ += 2;
    return value;
  }
  int32_t ReadInt32() {
    Require(4);
    const auto value = static_cast<int32_t>(ReadBigEndianUInt32(View(read_pos_, 4), 0));
    read_pos_ += 4;
    return value;
  }
  std::string ReadCString() {
    const size_t end = data_.find('\0', read_pos_);
    if (end == std::string::npos) {
      throw ProtocolError("unterminated string in message");
    }
    std::string value = data_.substr(read_pos_, end - read_pos_);
    read_pos_ = end + 1;
    return value;
  }
  std::string ReadBytes(size_t count) {
    Require(count);
    std::string value = data_.substr(read_pos_, count);
    read_pos_ += count;
    return value;
  }

private:
  void Require(size_t count) const {
    if (Remaining() < count) {
      throw ProtocolError("truncated message");
    }
  }

  [[nodiscard]] std::string_view View(size_t offset, size_t count) const {
    return std::string_view(data_).substr(offset, count);
  }

  std::string data_;
  size_t read_pos_ = 0;
};

}
