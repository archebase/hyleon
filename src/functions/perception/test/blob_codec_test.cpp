#include "duckdb/hyleon/functions/perception/blob_codec.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::testing;

namespace duckdb::hyleon::functions::perception {

namespace {

void AppendMagic(std::string& frame) {
  frame.push_back(static_cast<char>(0x28));
  frame.push_back(static_cast<char>(0xB5));
  frame.push_back(static_cast<char>(0x2F));
  frame.push_back(static_cast<char>(0xFD));
}

void AppendDeclaredContentSize(std::string& frame, uint64_t declared) {
  ::hyleon::common::bytes::WriteU64(frame, declared);
}

void AppendLastRawBlockHeader(std::string& frame, size_t block_size) {
  const auto header = (static_cast<uint64_t>(block_size) << 3U) | 0x01ULL;
  ::hyleon::common::bytes::WriteLittleEndian(frame, header, 3);
}

std::string FrameDeclaringContentSize(uint64_t declared, const std::string& block_payload,
                                      size_t block_size) {
  std::string frame;
  AppendMagic(frame);
  frame.push_back(static_cast<char>(0xC0));
  frame.push_back(static_cast<char>(0x00));
  AppendDeclaredContentSize(frame, declared);
  AppendLastRawBlockHeader(frame, block_size);
  frame.append(block_payload);
  return frame;
}

std::string SkippableFrame() {
  std::string frame;
  frame.push_back(static_cast<char>(0x50));
  frame.push_back(static_cast<char>(0x2A));
  frame.push_back(static_cast<char>(0x4D));
  frame.push_back(static_cast<char>(0x18));
  frame.push_back(static_cast<char>(0x04));
  frame.push_back(static_cast<char>(0x00));
  frame.push_back(static_cast<char>(0x00));
  frame.push_back(static_cast<char>(0x00));
  frame.append(std::string("meta"));
  return frame;
}

}

TEST_CASE("a blob survives a zstd round trip", "[blob_codec]") {
  std::string block;
  for (int index = 0; index < 4096; index++) {
    const auto sample = static_cast<uint16_t>(index % 7 == 0 ? index : 1000);
    ::hyleon::common::bytes::WriteU16(block, sample);
  }

  const auto compressed = ZstdCompress(block, 3);
  REQUIRE(!compressed.empty());
  REQUIRE((compressed.size() < block.size()));
  REQUIRE((ZstdDecompress(compressed) == block));
}

TEST_CASE("an empty blob survives a zstd round trip", "[blob_codec]") {
  const auto compressed = ZstdCompress(std::string(), 3);
  REQUIRE(!compressed.empty());
  REQUIRE(ZstdDecompress(compressed).empty());
}

TEST_CASE("a blob larger than the streaming chunk survives a zstd round trip", "[blob_codec]") {
  constexpr size_t kBlockBytes = 256ULL * 1024;
  std::string block;
  block.reserve(kBlockBytes);
  uint64_t state = 0x9E3779B97F4A7C15ULL;
  for (size_t index = 0; index < kBlockBytes; index++) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    block.push_back(static_cast<char>(state >> 33U));
  }

  const auto compressed = ZstdCompress(block, 3);
  REQUIRE((ZstdDecompress(compressed) == block));
}

TEST_CASE("a level outside the zstd range is refused", "[blob_codec]") {
  REQUIRE_THROWS_AS(ZstdCompress(std::string(16, 'x'), 0), InvalidInputException);
  REQUIRE_THROWS_AS(ZstdCompress(std::string(16, 'x'), 23), InvalidInputException);
}

TEST_CASE("bytes that are not a zstd frame are refused", "[blob_codec]") {
  REQUIRE_THROWS_AS(ZstdDecompress(std::string("not a frame")), InvalidInputException);
  REQUIRE_THROWS_AS(ZstdDecompress(std::string()), InvalidInputException);
}

TEST_CASE("a frame declaring a huge content size is refused", "[blob_codec]") {
  REQUIRE_THROWS_AS(ZstdDecompress(FrameDeclaringContentSize(1ULL << 40U, std::string(), 0)),
                    InvalidInputException);
}

TEST_CASE("a truncated frame declaring a huge content size is refused", "[blob_codec]") {
  REQUIRE_THROWS_AS(ZstdDecompress(FrameDeclaringContentSize(1ULL << 40U, std::string(2, 'x'), 8)),
                    InvalidInputException);
}

TEST_CASE("a frame carrying more than it declares is refused", "[blob_codec]") {
  REQUIRE_THROWS_AS(ZstdDecompress(FrameDeclaringContentSize(4, std::string(8, 'x'), 8)),
                    InvalidInputException);
}

TEST_CASE("bytes past the end of a zstd frame are refused", "[blob_codec]") {
  auto compressed = ZstdCompress(std::string(64, 'x'), 3);
  compressed.append(std::string("trailing bytes"));
  REQUIRE_THROWS_AS(ZstdDecompress(compressed), InvalidInputException);
}

TEST_CASE("a frame followed by a skippable frame is accepted", "[blob_codec]") {
  const std::string block(64, 'x');
  auto compressed = ZstdCompress(block, 3);
  compressed.append(SkippableFrame());
  REQUIRE((ZstdDecompress(compressed) == block));
}

}

TEST_CASE("zstd_compress writes each row of a chunk into its own column slot", "[blob_codec]") {
  ::hyleon::testing::EngineFixture fixture;
  const auto rows = ::hyleon::testing::QueryRowsAsText(
      fixture.Session(),
      "SELECT zstd_decompress(zstd_compress(CAST(t AS BLOB), 3)) = CAST(t AS BLOB), "
      "octet_length(zstd_compress(CAST(t AS BLOB), 3)) > 0 FROM ("
      "SELECT repeat('a', 64) || i::VARCHAR AS t FROM range(4) t(i)) q ORDER BY t");
  REQUIRE((rows.size() == 4));
  for (const auto& row : rows) {
    REQUIRE((row == "true|true"));
  }
}
