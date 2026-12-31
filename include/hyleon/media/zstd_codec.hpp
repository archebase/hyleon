#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include <zstd.h>

#include "duckdb/common/exception.hpp"

namespace hyleon::media {

using duckdb::InvalidInputException;
using duckdb::OutOfMemoryException;

inline constexpr int32_t kMinZstdLevel = 1;
inline constexpr int32_t kMaxZstdLevel = 22;
inline constexpr size_t kZstdStreamChunkBytes = 64ULL * 1024;

inline void RequireZstdLevel(int32_t level, const char* what) {
  if (level < kMinZstdLevel || level > kMaxZstdLevel) {
    throw InvalidInputException("%s: zstd level must be between %d and %d, %d given", what,
                                kMinZstdLevel, kMaxZstdLevel, level);
  }
}

inline size_t DeclaredZstdFrameSize(std::string_view compressed) {
  if (compressed.empty()) {
    throw InvalidInputException("zstd frame must not be empty");
  }
  const auto declared = duckdb_zstd::ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (declared == ZSTD_CONTENTSIZE_ERROR) {
    throw InvalidInputException("the bytes are not a zstd frame");
  }
  if (declared == ZSTD_CONTENTSIZE_UNKNOWN) {
    throw InvalidInputException("the zstd frame does not declare its decompressed size");
  }
  return static_cast<size_t>(declared);
}

inline std::string ZstdCompressFrame(std::string_view input, int32_t level, const char* what) {
  RequireZstdLevel(level, what);
  const auto bound = duckdb_zstd::ZSTD_compressBound(input.size());
  std::string compressed(bound, '\0');
  const auto written = duckdb_zstd::ZSTD_compress(compressed.data(), compressed.size(),
                                                  input.data(), input.size(), level);
  if (duckdb_zstd::ZSTD_isError(written) != 0U) {
    throw InvalidInputException("%s: cannot compress with zstd: %s", what,
                                duckdb_zstd::ZSTD_getErrorName(written));
  }
  compressed.resize(written);
  return compressed;
}

struct ZstdDStreamDeleter {
  void operator()(duckdb_zstd::ZSTD_DStream* stream) const {
    duckdb_zstd::ZSTD_freeDStream(stream);
  }
};

inline std::string ZstdDecompressStream(std::string_view compressed, size_t declared,
                                        const char* what) {
  const std::unique_ptr<duckdb_zstd::ZSTD_DStream, ZstdDStreamDeleter> stream(
      duckdb_zstd::ZSTD_createDStream());
  if (stream == nullptr) {
    throw OutOfMemoryException("%s: cannot allocate a zstd decompression stream", what);
  }
  const auto initialized = duckdb_zstd::ZSTD_initDStream(stream.get());
  if (duckdb_zstd::ZSTD_isError(initialized) != 0U) {
    throw InvalidInputException("%s: cannot decompress with zstd: %s", what,
                                duckdb_zstd::ZSTD_getErrorName(initialized));
  }
  duckdb_zstd::ZSTD_inBuffer source{compressed.data(), compressed.size(), 0};
  std::array<char, kZstdStreamChunkBytes> chunk{};
  std::string decompressed;
  size_t remaining = 1;
  while (source.pos < source.size) {
    const auto consumed = source.pos;
    duckdb_zstd::ZSTD_outBuffer target{chunk.data(), chunk.size(), 0};
    remaining = duckdb_zstd::ZSTD_decompressStream(stream.get(), &target, &source);
    if (duckdb_zstd::ZSTD_isError(remaining) != 0U) {
      throw InvalidInputException("%s: cannot decompress with zstd: %s", what,
                                  duckdb_zstd::ZSTD_getErrorName(remaining));
    }
    if (target.pos > declared - decompressed.size()) {
      throw InvalidInputException("%s: the zstd frame expands past the %zu bytes it declares", what,
                                  declared);
    }
    decompressed.append(chunk.data(), target.pos);
    if (target.pos == 0 && source.pos == consumed) {
      throw InvalidInputException("%s: the zstd frame stalls after %zu bytes", what,
                                  decompressed.size());
    }
  }
  if (remaining != 0) {
    throw InvalidInputException("%s: the zstd frame is truncated after %zu of %zu declared bytes",
                                what, decompressed.size(), declared);
  }
  if (decompressed.size() != declared) {
    throw InvalidInputException("%s: the zstd frame produced %zu bytes, but declares %zu bytes",
                                what, decompressed.size(), declared);
  }
  return decompressed;
}

}
