#include "catch.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "little_endian.hpp"

namespace {

using duckdb::ByteSwap;
using duckdb::HasPrefix;
using duckdb::HasSuffix;
using duckdb::InvalidInputException;
using duckdb::LittleEndianByteCursor;
using duckdb::ReadBigEndianU16;
using duckdb::ReadBigEndianU16At;
using duckdb::ReadBigEndianU32;
using duckdb::ReadBigEndianU32At;
using duckdb::ReadBigEndianU64;
using duckdb::ReadBigEndianU64At;
using duckdb::ReadF64;
using duckdb::ReadF64At;
using duckdb::ReadU16;
using duckdb::ReadU16At;
using duckdb::ReadU32;
using duckdb::ReadU32At;
using duckdb::ReadU64;
using duckdb::ReadVarint;
using duckdb::VarintStatus;
using duckdb::WriteBigEndianU16;
using duckdb::WriteBigEndianU16At;
using duckdb::WriteBigEndianU32;
using duckdb::WriteBigEndianU64;
using duckdb::WriteI16;
using duckdb::WriteLenPrefixedBytes;
using duckdb::WriteU16;
using duckdb::WriteU16At;
using duckdb::WriteU32;
using duckdb::WriteU32At;
using duckdb::WriteU64;
using duckdb::WriteVarint;

std::string Bytes(std::initializer_list<uint8_t> bytes) {
  std::string out;
  for (const uint8_t byte : bytes) {
    out.push_back(static_cast<char>(byte));
  }
  return out;
}

std::string Hex(const std::string& bytes) {
  static constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char byte : bytes) {
    const auto value = static_cast<uint8_t>(byte);
    out.push_back(kDigits[value >> 4U]);
    out.push_back(kDigits[value & 0x0FU]);
  }
  return out;
}

}

TEST_CASE("every width reads the little-endian bytes it was written", "[little_endian]") {
  SECTION("a known byte sequence per width") {
    REQUIRE((ReadU16(Bytes({0x34, 0x12}), 0) == 0x1234));
    REQUIRE((ReadU32(Bytes({0x78, 0x56, 0x34, 0x12}), 0) == 0x12345678U));
    REQUIRE((ReadU64(Bytes({0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01}), 0) ==
             0x0123456789ABCDEFULL));
  }
  SECTION("an offset into a longer buffer") {
    const auto bytes = Bytes({0xFF, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12});
    REQUIRE((ReadU16(bytes, 1) == 0x1234));
    REQUIRE((ReadU32(bytes, 3) == 0x12345678U));
  }
  SECTION("the boundary values") {
    REQUIRE((ReadU16(Bytes({0x00, 0x00}), 0) == 0));
    REQUIRE((ReadU16(Bytes({0xFF, 0xFF}), 0) == std::numeric_limits<uint16_t>::max()));
    REQUIRE((ReadU32(Bytes({0xFF, 0xFF, 0xFF, 0xFF}), 0) == std::numeric_limits<uint32_t>::max()));
    REQUIRE((ReadU64(Bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}), 0) ==
             std::numeric_limits<uint64_t>::max()));
  }
}

TEST_CASE("every width writes the little-endian bytes it reads back", "[little_endian]") {
  std::string out;
  WriteU16(out, 0x1234);
  REQUIRE((Hex(out) == "3412"));
  out.clear();
  WriteU32(out, 0x12345678U);
  REQUIRE((Hex(out) == "78563412"));
  out.clear();
  WriteU64(out, 0x0123456789ABCDEFULL);
  REQUIRE((Hex(out) == "efcdab8967452301"));
  out.clear();
  WriteU16(out, 0);
  WriteU32(out, std::numeric_limits<uint32_t>::max());
  WriteU64(out, 1);
  REQUIRE((Hex(out) == "0000ffffffff0100000000000000"));
}

TEST_CASE("every width round-trips the value it was given", "[little_endian]") {
  const std::vector<uint64_t> values = {0,
                                        1,
                                        0x7F,
                                        0x80,
                                        0xFF,
                                        0x1234,
                                        0xFFFF,
                                        0x12345678ULL,
                                        0xFFFFFFFFULL,
                                        0x0123456789ABCDEFULL,
                                        std::numeric_limits<uint64_t>::max()};
  for (const uint64_t value : values) {
    INFO(value);
    std::string out;
    WriteU16(out, static_cast<uint16_t>(value));
    REQUIRE((ReadU16(out, 0) == static_cast<uint16_t>(value)));
    out.clear();
    WriteU32(out, static_cast<uint32_t>(value));
    REQUIRE((ReadU32(out, 0) == static_cast<uint32_t>(value)));
    out.clear();
    WriteU64(out, value);
    REQUIRE((ReadU64(out, 0) == value));
  }
}

TEST_CASE("the big-endian reader and writer agree with each other", "[little_endian]") {
  SECTION("a known byte sequence per width") {
    REQUIRE((ReadBigEndianU16(Bytes({0x12, 0x34}), 0) == 0x1234));
    REQUIRE((ReadBigEndianU32(Bytes({0x12, 0x34, 0x56, 0x78}), 0) == 0x12345678U));
    REQUIRE((ReadBigEndianU64(Bytes({0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF}), 0) ==
             0x0123456789ABCDEFULL));
  }
  SECTION("the widths serialize to the same bytes the reader expects") {
    std::string out;
    WriteBigEndianU16(out, 0x1234);
    REQUIRE((Hex(out) == "1234"));
    out.clear();
    WriteBigEndianU32(out, 0x12345678U);
    REQUIRE((Hex(out) == "12345678"));
    out.clear();
    WriteBigEndianU64(out, 0x0123456789ABCDEFULL);
    REQUIRE((Hex(out) == "0123456789abcdef"));
  }
  SECTION("the little-endian and big-endian renderings of one value mirror each other") {
    const uint32_t value = 0x11223344U;
    std::string little;
    std::string big;
    WriteU32(little, value);
    WriteBigEndianU32(big, value);
    REQUIRE((Hex(little) == "44332211"));
    REQUIRE((Hex(big) == "11223344"));
    REQUIRE((ReadU32(big, 0) == ByteSwap(value)));
  }
  SECTION("round trips at the boundary values") {
    for (const uint64_t value :
         {static_cast<uint64_t>(0), static_cast<uint64_t>(1), static_cast<uint64_t>(0xFFFF),
          static_cast<uint64_t>(0xFFFFFFFF), static_cast<uint64_t>(0x0123456789ABCDEF),
          std::numeric_limits<uint64_t>::max()}) {
      INFO(value);
      std::string out;
      WriteBigEndianU16(out, static_cast<uint16_t>(value));
      WriteBigEndianU32(out, static_cast<uint32_t>(value));
      WriteBigEndianU64(out, value);
      REQUIRE((ReadBigEndianU16(out, 0) == static_cast<uint16_t>(value)));
      REQUIRE((ReadBigEndianU32(out, 2) == static_cast<uint32_t>(value)));
      REQUIRE((ReadBigEndianU64(out, 6) == value));
    }
  }
}

TEST_CASE("the in-place writers land at the offset they were given", "[little_endian]") {
  std::string buffer(10, '\xEE');
  WriteU16At(buffer.data(), 1, 0xBEEF);
  WriteU32At(buffer.data(), 3, 0x12345678U);
  WriteBigEndianU16At(buffer.data(), 7, 0xBEEF);
  REQUIRE((Hex(buffer) == "eeefbe78563412beefee"));
}

TEST_CASE("the in-place readers read at the offset they were given", "[little_endian]") {
  const std::string buffer = Bytes({0xEE, 0xEF, 0xBE, 0x78, 0x56, 0x34, 0x12});
  REQUIRE((ReadU16At(buffer.data(), 1) == 0xBEEF));
  REQUIRE((ReadU32At(buffer.data(), 3) == 0x12345678U));
  const std::string wide = Bytes({0xEE, 0xBE, 0xEF, 0x01, 0x23, 0x45, 0x67, 0x89, 0xAB});
  REQUIRE((ReadBigEndianU16At(wide.data(), 1) == 0xBEEF));
  REQUIRE((ReadBigEndianU32At(wide.data(), 1) == 0xBEEF0123U));
  REQUIRE((ReadBigEndianU64At(wide.data(), 1) == 0xBEEF0123456789ABULL));
}

TEST_CASE("a read past the end of a buffer is refused", "[little_endian]") {
  const std::string short_buffer = Bytes({0x01, 0x02, 0x03});
  REQUIRE_THROWS_AS(ReadU16(short_buffer, 2), InvalidInputException);
  REQUIRE_THROWS_AS(ReadU32(short_buffer, 0), InvalidInputException);
  REQUIRE_THROWS_AS(ReadU64(short_buffer, 0), InvalidInputException);
  REQUIRE_THROWS_AS(ReadU16("", 0), InvalidInputException);
  REQUIRE_THROWS_AS(ReadBigEndianU16(short_buffer, 2), InvalidInputException);
  REQUIRE_THROWS_AS(ReadBigEndianU32(short_buffer, 0), InvalidInputException);
  REQUIRE_THROWS_AS(ReadF64(short_buffer, 0), InvalidInputException);
  REQUIRE_THROWS_AS(ReadU16(short_buffer, static_cast<size_t>(-1)), InvalidInputException);
}

TEST_CASE("the floating-point readers see the little-endian bits", "[little_endian]") {
  const std::string buffer = Bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x3F, 0xEE});
  REQUIRE((ReadF64At(buffer.data(), 0) == 1.0));
  REQUIRE((ReadF64(buffer, 0) == 1.0));
}

TEST_CASE("WriteI16 writes the little-endian two's complement bytes", "[little_endian]") {
  std::string buffer(4, '\xEE');
  WriteI16(buffer.data(), 0, static_cast<int16_t>(-2));
  WriteI16(buffer.data(), 2, static_cast<int16_t>(258));
  REQUIRE((Hex(buffer) == "feff0201"));
  REQUIRE((ReadU16(buffer, 0) == 0xFFFE));
  REQUIRE((static_cast<int16_t>(ReadU16(buffer, 0)) == -2));
  REQUIRE((ReadU16(buffer, 2) == 258));
}

TEST_CASE("MakeU32 keeps counts that fit and refuses the ones that do not", "[little_endian]") {
  REQUIRE((duckdb::MakeU32(0, "test count") == 0U));
  REQUIRE((duckdb::MakeU32(std::numeric_limits<uint32_t>::max(), "test count") ==
           std::numeric_limits<uint32_t>::max()));
  try {
    duckdb::MakeU32(static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1, "test count");
    FAIL("a u32 count above 4294967295 was accepted");
  } catch (const InvalidInputException& error) {
    const std::string text(error.what());
    REQUIRE((text.find("test count") != std::string::npos));
    REQUIRE((text.find("4294967295") != std::string::npos));
  }
}

TEST_CASE("MakeU16 keeps counts that fit and refuses the ones that do not", "[little_endian]") {
  REQUIRE((duckdb::MakeU16(0, "test count") == 0));
  REQUIRE((duckdb::MakeU16(std::numeric_limits<uint16_t>::max(), "test count") ==
           std::numeric_limits<uint16_t>::max()));
  try {
    duckdb::MakeU16(static_cast<uint64_t>(std::numeric_limits<uint16_t>::max()) + 1, "test count");
    FAIL("a u16 count above 65535 was accepted");
  } catch (const InvalidInputException& error) {
    const std::string text(error.what());
    REQUIRE((text.find("test count") != std::string::npos));
    REQUIRE((text.find("65535") != std::string::npos));
  }
}

TEST_CASE("WriteLenPrefixedBytes puts the byte count in front of the value", "[little_endian]") {
  std::string out;
  WriteLenPrefixedBytes(out, "abc");
  REQUIRE((Hex(out) == "03000000616263"));
  out.clear();
  WriteLenPrefixedBytes(out, "");
  REQUIRE((Hex(out) == "00000000"));
  out.clear();
  WriteLenPrefixedBytes(out, "xy");
  WriteLenPrefixedBytes(out, "z");
  REQUIRE((Hex(out) == "020000007879010000007a"));
}

TEST_CASE("WriteLenPrefixedBytes names the field it cannot prefix", "[little_endian]") {
  std::string out;
  const char one_byte = 'x';
  const std::string_view too_long(&one_byte,
                                  static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1);
  try {
    WriteLenPrefixedBytes(out, too_long, "channel topic");
    FAIL("a field above 4294967295 bytes was accepted");
  } catch (const InvalidInputException& error) {
    const std::string text(error.what());
    REQUIRE((text.find("channel topic") != std::string::npos));
    REQUIRE((text.find("4294967295") != std::string::npos));
  }
  REQUIRE(out.empty());
}

TEST_CASE("the byte prefix and suffix checks compare the whole needle", "[little_endian]") {
  SECTION("a prefix shorter than the bytes it starts") {
    REQUIRE(HasPrefix("ABCDEF", "ABC"));
    REQUIRE(!HasPrefix("ABCDEF", "ABD"));
    REQUIRE(!HasPrefix("ABCDEF", "ABCDEFG"));
  }
  SECTION("a buffer that is exactly the needle") {
    REQUIRE(HasPrefix("ABC", "ABC"));
    REQUIRE(HasPrefix("", ""));
  }
  SECTION("bytes that carry a NUL inside the needle") {
    const std::string mcap = Bytes({0x89, 'M', 'C', 'A', 'P', '0', '\r', '\n'});
    REQUIRE(HasPrefix(mcap + "rest", mcap));
    REQUIRE(!HasPrefix(mcap.substr(0, 7), mcap));
  }
  SECTION("a suffix shorter than the bytes it ends") {
    REQUIRE(HasSuffix("ABCDEF", "DEF"));
    REQUIRE(!HasSuffix("ABCDEF", "DEG"));
    REQUIRE(!HasSuffix("ABCDEF", "XYZABCDEF"));
  }
  SECTION("a buffer that is exactly the suffix") {
    REQUIRE(HasSuffix("DEF", "DEF"));
    REQUIRE(HasSuffix("", ""));
  }
}

TEST_CASE("ByteSwap reverses the bytes of an unsigned value", "[little_endian]") {
  REQUIRE((ByteSwap(static_cast<uint16_t>(0x1234)) == 0x3412));
  REQUIRE((ByteSwap(0x12345678U) == 0x78563412U));
  REQUIRE((ByteSwap(0x0123456789ABCDEFULL) == 0xEFCDAB8967452301ULL));
  REQUIRE((ByteSwap(static_cast<uint8_t>(0xAB)) == 0xAB));
}

TEST_CASE("a varint round-trips the values LEB128 can carry", "[little_endian]") {
  const std::vector<uint64_t> values = {0,
                                        1,
                                        127,
                                        128,
                                        300,
                                        16383,
                                        16384,
                                        0x7FFFFFFFULL,
                                        0x0123456789ABCDEFULL,
                                        std::numeric_limits<uint64_t>::max()};
  for (const uint64_t value : values) {
    INFO(value);
    std::string encoded;
    WriteVarint(encoded, value);
    REQUIRE((encoded.size() <= 10));
    size_t offset = 0;
    uint64_t decoded = 0;
    REQUIRE((ReadVarint(encoded, offset, decoded) == VarintStatus::Ok));
    REQUIRE((decoded == value));
    REQUIRE((offset == encoded.size()));
  }
}

TEST_CASE("a varint writes the reference encoding", "[little_endian]") {
  const std::vector<std::pair<uint64_t, std::string>> rows = {
      {0, "00"},
      {1, "01"},
      {127, "7f"},
      {128, "8001"},
      {300, "ac02"},
      {16384, "808001"},
      {std::numeric_limits<uint64_t>::max(), "ffffffffffffffffff01"},
  };
  for (const auto& [value, expected] : rows) {
    INFO(value);
    std::string encoded;
    WriteVarint(encoded, value);
    REQUIRE((Hex(encoded) == expected));
  }
}

TEST_CASE("a varint reports why it stopped short", "[little_endian]") {
  SECTION("a message that ends inside a varint is truncated") {
    size_t offset = 0;
    uint64_t value = 0;
    REQUIRE((ReadVarint(Bytes({0x80}), offset, value) == VarintStatus::Truncated));
    REQUIRE((offset == 1));
    REQUIRE((value == 0));
    offset = 0;
    REQUIRE((ReadVarint("", offset, value) == VarintStatus::Truncated));
  }
  SECTION("a varint longer than 64 bits overflows") {
    std::string encoded(10, static_cast<char>(0xFF));
    encoded.push_back(static_cast<char>(0x01));
    size_t offset = 0;
    uint64_t value = 0;
    REQUIRE((ReadVarint(encoded, offset, value) == VarintStatus::Overflow));
    REQUIRE((offset == 10));
  }
  SECTION("ten continuation bytes are the last ones a 64-bit varint can carry") {
    std::string encoded(9, static_cast<char>(0xFF));
    encoded.push_back(static_cast<char>(0x01));
    size_t offset = 0;
    uint64_t value = 0;
    REQUIRE((ReadVarint(encoded, offset, value) == VarintStatus::Ok));
    REQUIRE((value == std::numeric_limits<uint64_t>::max()));
  }
  SECTION("a tenth byte that carries bits above bit 63 overflows") {
    for (const uint8_t tail : {uint8_t{0x02}, uint8_t{0x03}, uint8_t{0x7E}, uint8_t{0x7F}}) {
      INFO("tenth byte: " << static_cast<unsigned>(tail));
      std::string encoded(9, static_cast<char>(0x80));
      encoded.push_back(static_cast<char>(tail));
      size_t offset = 0;
      uint64_t value = 0;
      REQUIRE((ReadVarint(encoded, offset, value) == VarintStatus::Overflow));
      REQUIRE((offset == 10));
    }
  }
}

TEST_CASE("a byte cursor reads every little-endian field in order", "[little_endian]") {
  const std::string payload =
      Bytes({0x34, 0x12, 0x78, 0x56, 0x34, 0x12, 0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23,
             0x01, 0x02, 0x02, 0x00, 0x00, 0x00, 'a',  'b',  't',  'a',  'i',  'l'});
  LittleEndianByteCursor cursor(payload, "the test buffer");
  REQUIRE((cursor.Remaining() == payload.size()));
  REQUIRE((cursor.U16() == 0x1234));
  REQUIRE((cursor.U32() == 0x12345678U));
  REQUIRE((cursor.U64() == 0x0123456789ABCDEFULL));
  REQUIRE((cursor.U8() == 0x02));
  REQUIRE((cursor.String() == "ab"));
  REQUIRE((cursor.Rest() == "tail"));
  REQUIRE((cursor.Remaining() == 0));
  REQUIRE((cursor.Rest().empty()));
}

TEST_CASE("a byte cursor names the buffer it could not read past", "[little_endian]") {
  const std::string payload = Bytes({0x34, 0x12});
  LittleEndianByteCursor cursor(payload, "the test buffer");
  REQUIRE((cursor.U16() == 0x1234));
  try {
    cursor.U64();
    FAIL("a cursor read past its last byte");
  } catch (const InvalidInputException& error) {
    const std::string text(error.what());
    REQUIRE(
        (text.find("the test buffer is truncated: 8 bytes wanted, 0 left") != std::string::npos));
  }
  REQUIRE((cursor.Remaining() == 0));
  try {
    cursor.Take(4);
    FAIL("a cursor took bytes past its last byte");
  } catch (const InvalidInputException& error) {
    const std::string text(error.what());
    REQUIRE(
        (text.find("the test buffer is truncated: 4 bytes wanted, 0 left") != std::string::npos));
  }
}
