#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/exception.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace hyleon::media {

using duckdb::InvalidInputException;

struct ImageSize {
  int32_t width = 0;
  int32_t height = 0;
};

struct ResizeOptions {
  int64_t max_dim = 0;
  int32_t quality = 0;
};

inline ImageSize FitWithin(ImageSize source, int64_t max_dim) {
  ImageSize size = source;
  const auto long_side = std::max(source.width, source.height);
  if (max_dim <= 0 || static_cast<int64_t>(long_side) <= max_dim) {
    return size;
  }
  const auto scale_side = [max_dim, long_side](int32_t side) {
    const auto scaled =
        (static_cast<int64_t>(side) * max_dim + static_cast<int64_t>(long_side) / 2) / long_side;
    return static_cast<int32_t>(std::max<int64_t>(scaled, 1));
  };
  size.width = scale_side(source.width);
  size.height = scale_side(source.height);
  return size;
}

inline int MjpegQScale(int32_t quality) {
  const auto scale = static_cast<int>(std::lround(31.0 - (quality - 1) * 30.0 / 99.0));
  return std::min(std::max(scale, 1), 31);
}

constexpr int kMjjpegDefaultQscale = 2;

inline int MjpegQScaleFor(int32_t quality) {
  return quality == 0 ? kMjjpegDefaultQscale : MjpegQScale(quality);
}

inline void ValidateResizeOptions(const ResizeOptions& options, bool allow_zero_max_dim) {
  if (options.max_dim < 0 || (options.max_dim == 0 && !allow_zero_max_dim)) {
    throw InvalidInputException(
        allow_zero_max_dim ? "max_dim must be 0 (keep the decoded size) or greater, got %lld"
                           : "max_dim must be greater than zero, got %lld",
        options.max_dim);
  }
  if (options.max_dim > static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
    throw InvalidInputException("max_dim %lld is larger than this engine can encode",
                                options.max_dim);
  }
  if (options.quality != 0 && (options.quality < 1 || options.quality > 100)) {
    throw InvalidInputException("JPEG quality must be between 1 and 100, got %d", options.quality);
  }
}

}
