#include "catch.hpp"

#include <string>

#include "duckdb/common/exception.hpp"
#include "zstd_codec.hpp"

namespace {

using duckdb::InvalidInputException;
using duckdb::physical_ai::DeclaredZstdFrameSize;
using duckdb::physical_ai::kMaxZstdLevel;
using duckdb::physical_ai::kMinZstdLevel;
using duckdb::physical_ai::ZstdCompressFrame;
using duckdb::physical_ai::ZstdDecompressStream;

constexpr const char* kContext = "zstd codec test";

std::string SampleBlock() {
  std::string block;
  for (int index = 0; index < 4096; index++) {
    block.push_back(static_cast<char>('a' + index % 7));
  }
  return block;
}

}

TEST_CASE("a zstd frame survives a compress and bounded decompress round trip", "[zstd_codec]") {
  const auto block = SampleBlock();
  const auto compressed = ZstdCompressFrame(block, 3, kContext);
  REQUIRE((ZstdDecompressStream(compressed, block.size(), kContext) == block));
}

TEST_CASE("a zstd compression level outside the supported range is refused", "[zstd_codec]") {
  REQUIRE_THROWS_AS(ZstdCompressFrame(SampleBlock(), kMinZstdLevel - 1, kContext),
                    InvalidInputException);
  REQUIRE_THROWS_AS(ZstdCompressFrame(SampleBlock(), kMaxZstdLevel + 1, kContext),
                    InvalidInputException);
}

TEST_CASE("a zstd frame expanding past its declared size is refused", "[zstd_codec]") {
  const auto block = SampleBlock();
  const auto compressed = ZstdCompressFrame(block, 3, kContext);
  REQUIRE_THROWS_AS(ZstdDecompressStream(compressed, block.size() - 1, kContext),
                    InvalidInputException);
}

TEST_CASE("a zstd frame shorter than its declared size is refused", "[zstd_codec]") {
  const auto block = SampleBlock();
  const auto compressed = ZstdCompressFrame(block, 3, kContext);
  REQUIRE_THROWS_AS(ZstdDecompressStream(compressed, block.size() + 1, kContext),
                    InvalidInputException);
}

TEST_CASE("a truncated zstd frame is refused", "[zstd_codec]") {
  const auto block = SampleBlock();
  auto compressed = ZstdCompressFrame(block, 3, kContext);
  compressed.resize(compressed.size() - 1);
  REQUIRE_THROWS_AS(ZstdDecompressStream(compressed, block.size(), kContext),
                    InvalidInputException);
}

TEST_CASE("a bounded zstd decompress refuses bytes that are not a frame", "[zstd_codec]") {
  REQUIRE_THROWS_AS(ZstdDecompressStream("not a zstd frame", 15, kContext), InvalidInputException);
}

TEST_CASE("the shared frame size reader refuses empty and non frame bytes", "[zstd_codec]") {
  REQUIRE_THROWS_AS(DeclaredZstdFrameSize(""), InvalidInputException);
  REQUIRE_THROWS_AS(DeclaredZstdFrameSize("not a zstd frame"), InvalidInputException);
  const auto block = SampleBlock();
  const auto compressed = ZstdCompressFrame(block, 3, kContext);
  REQUIRE((DeclaredZstdFrameSize(compressed) == block.size()));
}
