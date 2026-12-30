#include "duckdb/hyleon/functions/perception/blob_codec.hpp"

#include <cstdint>
#include <string>

#include "duckdb/hyleon/media/ffmpeg_support.hpp"
#include "duckdb/hyleon/media/zstd_codec.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;

namespace duckdb::hyleon::functions::perception {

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
