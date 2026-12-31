#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"

namespace hyleon::common {

using duckdb::const_char_ptr_cast;
using duckdb::const_data_ptr_t;
using duckdb::hugeint_t;
using duckdb::InvalidInputException;
using duckdb::NumericCast;
using std::string;

inline constexpr bool kLittleEndianHost = std::endian::native == std::endian::little;

template <class T>
constexpr T ByteSwap(T value) {
  static_assert(std::is_unsigned_v<T>, "ByteSwap takes an unsigned integer");
  T swapped = 0;
  for (size_t byte_idx = 0; byte_idx < sizeof(T); byte_idx++) {
    swapped = static_cast<T>((static_cast<uint64_t>(swapped) << 8U) |
                             (static_cast<uint64_t>(value) & 0xFFU));
    value = static_cast<T>(value >> 8U);
  }
  return swapped;
}

inline std::span<const char> ByteRange(const char* data, size_t offset, size_t count) {
  return std::span(data, offset + count).subspan(offset, count);
}

inline std::span<char> ByteRange(char* data, size_t offset, size_t count) {
  return std::span(data, offset + count).subspan(offset, count);
}

inline bool HasPrefix(std::string_view bytes, std::string_view prefix) {
  return bytes.size() >= prefix.size() && bytes.compare(0, prefix.size(), prefix) == 0;
}

inline bool HasSuffix(std::string_view bytes, std::string_view suffix) {
  return bytes.size() >= suffix.size() &&
         bytes.compare(bytes.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline void RequireReadable(std::string_view bytes, size_t offset, size_t count) {
  if (offset > bytes.size() || count > bytes.size() - offset) {
    throw InvalidInputException(
        "byte range [%llu, %llu) runs past the %llu bytes available", static_cast<uint64_t>(offset),
        static_cast<uint64_t>(offset + count), static_cast<uint64_t>(bytes.size()));
  }
}

inline uint8_t ReadU8(std::string_view bytes, size_t offset) {
  RequireReadable(bytes, offset, 1);
  return static_cast<uint8_t>(bytes[offset]);
}

template <class T>
T ReadUnsigned(std::string_view bytes, size_t offset, bool big_endian) {
  static_assert(std::is_unsigned_v<T>, "ReadUnsigned reads an unsigned integer");
  RequireReadable(bytes, offset, sizeof(T));
  T value = 0;
  for (size_t byte_idx = 0; byte_idx < sizeof(T); byte_idx++) {
    value = static_cast<T>((static_cast<uint64_t>(value) << 8U) |
                           static_cast<uint64_t>(static_cast<uint8_t>(bytes[offset + byte_idx])));
  }
  return big_endian || !kLittleEndianHost ? value : ByteSwap(value);
}

inline uint16_t ReadU16(std::string_view bytes, size_t offset) {
  return ReadUnsigned<uint16_t>(bytes, offset, false);
}

inline uint32_t ReadU32(std::string_view bytes, size_t offset) {
  return ReadUnsigned<uint32_t>(bytes, offset, false);
}

inline uint64_t ReadU64(std::string_view bytes, size_t offset) {
  return ReadUnsigned<uint64_t>(bytes, offset, false);
}

inline uint16_t ReadBigEndianU16(std::string_view bytes, size_t offset) {
  return ReadUnsigned<uint16_t>(bytes, offset, true);
}

inline uint32_t ReadBigEndianU32(std::string_view bytes, size_t offset) {
  return ReadUnsigned<uint32_t>(bytes, offset, true);
}

inline uint64_t ReadBigEndianU64(std::string_view bytes, size_t offset) {
  return ReadUnsigned<uint64_t>(bytes, offset, true);
}

inline uint16_t ReadU16At(const char* data, size_t offset) {
  return ReadU16(std::string_view(data, offset + 2), offset);
}

inline uint32_t ReadU32At(const char* data, size_t offset) {
  return ReadU32(std::string_view(data, offset + 4), offset);
}

template <class T>
T ReadUnsignedAt(const char* data, size_t offset, bool big_endian) {
  static_assert(std::is_unsigned_v<T>, "ReadUnsignedAt reads an unsigned integer");
  const std::string_view bytes(data, offset + sizeof(T));
  return big_endian ? ReadUnsigned<T>(bytes, offset, true) : ReadUnsigned<T>(bytes, offset, false);
}

inline uint16_t ReadBigEndianU16At(const char* data, size_t offset) {
  return ReadUnsignedAt<uint16_t>(data, offset, true);
}

inline uint32_t ReadBigEndianU32At(const char* data, size_t offset) {
  return ReadUnsignedAt<uint32_t>(data, offset, true);
}

inline uint64_t ReadBigEndianU64At(const char* data, size_t offset) {
  return ReadUnsignedAt<uint64_t>(data, offset, true);
}

inline double ReadF64(std::string_view bytes, size_t offset) {
  static_assert(sizeof(double) == sizeof(uint64_t), "double must be 64-bit IEEE754");
  const auto bits = ReadU64(bytes, offset);
  double value = 0;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

inline double ReadF64At(const char* data, size_t offset) {
  return ReadF64(std::string_view(data, offset + sizeof(uint64_t)), offset);
}

class LittleEndianByteCursor {
public:
  LittleEndianByteCursor(std::string_view bytes, const char* what) : what_(what), bytes_(bytes) {}

  [[nodiscard]] size_t Remaining() const {
    return bytes_.size() - offset_;
  }

  std::string_view Take(size_t count) {
    if (count > Remaining()) {
      throw InvalidInputException("%s is truncated: %llu bytes wanted, %llu left", what_,
                                  static_cast<uint64_t>(count), static_cast<uint64_t>(Remaining()));
    }
    const auto taken = bytes_.substr(offset_, count);
    offset_ += count;
    return taken;
  }

  uint8_t U8() {
    return static_cast<uint8_t>(Take(1)[0]);
  }

  uint16_t U16() {
    return ReadU16(Take(2), 0);
  }

  uint32_t U32() {
    return ReadU32(Take(4), 0);
  }

  uint64_t U64() {
    return ReadU64(Take(8), 0);
  }

  std::string_view Rest() {
    return Take(Remaining());
  }

  std::string_view String() {
    return Take(U32());
  }

private:
  const char* what_;
  std::string_view bytes_;
  size_t offset_ = 0;
};

inline void WriteU8(string& out, uint8_t v) {
  out.push_back(static_cast<char>(v));
}

template <class T>
void WriteUnsigned(string& out, T value, size_t width, bool big_endian) {
  static_assert(std::is_unsigned_v<T>, "WriteUnsigned writes an unsigned integer");
  for (size_t byte_idx = 0; byte_idx < width; byte_idx++) {
    const size_t shift = big_endian ? (width - 1 - byte_idx) * 8U : byte_idx * 8U;
    out.push_back(static_cast<char>((static_cast<uint64_t>(value) >> shift) & 0xFFU));
  }
}

inline void WriteLittleEndian(string& out, uint64_t value, idx_t width) {
  WriteUnsigned(out, value, static_cast<size_t>(width), false);
}

inline void WriteU16(string& out, uint16_t v) {
  WriteLittleEndian(out, v, 2);
}

inline void WriteU32(string& out, uint32_t v) {
  WriteLittleEndian(out, v, 4);
}

inline void WriteU64(string& out, uint64_t v) {
  WriteLittleEndian(out, v, 8);
}

template <class T>
void WriteAt(char* data, size_t offset, T value, size_t width, bool big_endian) {
  auto bytes = ByteRange(data, offset, width);
  for (size_t byte_idx = 0; byte_idx < width; byte_idx++) {
    const size_t shift = big_endian ? (width - 1 - byte_idx) * 8U : byte_idx * 8U;
    bytes[byte_idx] = static_cast<char>(static_cast<uint64_t>(value) >> shift);
  }
}

inline void WriteU16At(char* data, size_t offset, uint16_t v) {
  WriteAt(data, offset, v, 2, false);
}

inline void WriteU32At(char* data, size_t offset, uint32_t v) {
  WriteAt(data, offset, v, 4, false);
}

inline void WriteU64At(char* data, size_t offset, uint64_t v) {
  WriteAt(data, offset, v, 8, false);
}

inline void WriteBigEndianU16(string& out, uint16_t v) {
  WriteUnsigned(out, v, 2, true);
}

inline void WriteBigEndianU32(string& out, uint32_t v) {
  WriteUnsigned(out, v, 4, true);
}

inline void WriteBigEndianU64(string& out, uint64_t v) {
  WriteUnsigned(out, v, 8, true);
}

inline void WriteBigEndianU16At(char* data, size_t offset, uint16_t v) {
  WriteAt(data, offset, v, 2, true);
}

inline void WriteBigEndianU32At(char* data, size_t offset, uint32_t v) {
  WriteAt(data, offset, v, 4, true);
}

inline void WriteI16(char* data, size_t offset, int16_t v) {
  WriteU16At(data, offset, static_cast<uint16_t>(v));
}

inline void WriteI32(string& out, int32_t v) {
  WriteU32(out, static_cast<uint32_t>(v));
}

inline void WriteI64(string& out, int64_t v) {
  WriteU64(out, static_cast<uint64_t>(v));
}

inline void WriteI128(string& out, hugeint_t v) {
  WriteU64(out, v.lower);
  WriteU64(out, static_cast<uint64_t>(v.upper));
}

inline void WriteF32(string& out, float v) {
  static_assert(sizeof(float) == sizeof(uint32_t), "float must be 32-bit IEEE754");
  uint32_t bits = 0;
  memcpy(&bits, &v, sizeof(bits));
  WriteU32(out, bits);
}

inline void WriteF64(string& out, double v) {
  static_assert(sizeof(double) == sizeof(uint64_t), "double must be 64-bit IEEE754");
  uint64_t bits = 0;
  memcpy(&bits, &v, sizeof(bits));
  WriteU64(out, bits);
}

inline void WriteBytes(string& out, const_data_ptr_t ptr, idx_t len) {
  out.append(const_char_ptr_cast(ptr), NumericCast<size_t>(len));
}

inline uint32_t MakeU32(uint64_t count, const char* what) {
  if (count > std::numeric_limits<uint32_t>::max()) {
    throw InvalidInputException("%s holds %llu, and a u32 count stops at %u", what, count,
                                std::numeric_limits<uint32_t>::max());
  }
  return static_cast<uint32_t>(count);
}

inline uint16_t MakeU16(uint64_t count, const char* what) {
  if (count > std::numeric_limits<uint16_t>::max()) {
    throw InvalidInputException("%s holds %llu, and a u16 count stops at %u", what, count,
                                static_cast<unsigned int>(std::numeric_limits<uint16_t>::max()));
  }
  return static_cast<uint16_t>(count);
}

inline void WriteLenPrefixedBytes(string& out, std::string_view bytes,
                                  const char* what = "length-prefixed bytes") {
  WriteU32(out, MakeU32(bytes.size(), what));
  out.append(bytes);
}

inline void WriteU32Count(string& out, uint64_t count, const char* what) {
  WriteU32(out, MakeU32(count, what));
}

enum class VarintStatus : uint8_t {
  Ok,
  Truncated,
  Overflow,
};

inline VarintStatus ReadVarint(std::string_view bytes, size_t& offset, uint64_t& value) {
  value = 0;
  for (size_t shift = 0; shift < 64; shift += 7) {
    if (offset >= bytes.size()) {
      return VarintStatus::Truncated;
    }
    const auto byte = static_cast<uint8_t>(bytes[offset++]);
    const auto payload = static_cast<uint64_t>(byte & 0x7FU);
    if (shift == 63 && payload > 1) {
      return VarintStatus::Overflow;
    }
    value |= payload << static_cast<unsigned int>(shift);
    if ((byte & 0x80U) == 0) {
      return VarintStatus::Ok;
    }
  }
  return VarintStatus::Overflow;
}

inline void WriteVarint(std::string& out, uint64_t value) {
  while (value >= 0x80) {
    out.push_back(static_cast<char>((value & 0x7FU) | 0x80U));
    value >>= 7U;
  }
  out.push_back(static_cast<char>(value));
}

inline constexpr uint32_t kCrC32Init = 0xffffffffU;

inline uint32_t Crc32Update(uint32_t crc, std::string_view data) {
  static constexpr std::array<uint32_t, 16> kTable = {
      0x00000000U, 0x1db71064U, 0x3b6e20c8U, 0x26d930acU, 0x76dc4190U, 0x6b6b51f4U,
      0x4db26158U, 0x5005713cU, 0xedb88320U, 0xf00f9344U, 0xd6d6a3e8U, 0xcb61b38cU,
      0x9b64c2b0U, 0x86d3d2d4U, 0xa00ae278U, 0xbdbdf21cU};
  for (const char byte : data) {
    crc ^= static_cast<uint8_t>(byte);
    crc = (crc >> 4U) ^ std::span(kTable)[crc & 0x0fU];
    crc = (crc >> 4U) ^ std::span(kTable)[crc & 0x0fU];
  }
  return crc;
}

inline uint32_t Crc32Final(uint32_t crc) {
  return ~crc;
}

inline uint32_t Crc32(std::string_view data) {
  return Crc32Final(Crc32Update(kCrC32Init, data));
}

}
