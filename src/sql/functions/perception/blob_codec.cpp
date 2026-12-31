#include "hyleon/sql/functions/blob_codec.hpp"

#include <cstdint>
#include <string>

#include "hyleon/media/ffmpeg_support.hpp"
#include "hyleon/media/zstd_codec.hpp"
using namespace ::duckdb;
namespace hyleon::media {}
using namespace hyleon::media;

namespace hyleon::sql {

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
