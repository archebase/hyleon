#include "blob_codec.hpp"

#include <cstdint>
#include <string>

#include "ffmpeg_support.hpp"
#include "zstd_codec.hpp"

namespace duckdb::physical_ai {

namespace {

constexpr const char* kBlobCodecContext = "zstd blob";

}

std::string ZstdCompress(const std::string& input, int32_t level) {
  return ZstdCompressFrame(input, level, kBlobCodecContext);
}

std::string ZstdDecompress(const std::string& input) {
  const auto declared = DeclaredZstdFrameSize(input);
  return GuardFailedAllocation(
      kBlobCodecContext, [&] { return ZstdDecompressStream(input, declared, kBlobCodecContext); });
}

}
