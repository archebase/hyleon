#pragma once

#include "hyleon/types/hyleon_types.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
namespace hyleon::types {}
using namespace hyleon::types;
using namespace ::hyleon::common;

namespace hyleon::testing {

inline hyleon::types::ImageValue Mono16Frame(int32_t width, int32_t height, int32_t step,
                                                     std::span<const uint16_t> samples = {},
                                                     char row_fill = '\0') {
  hyleon::types::ImageValue image;
  image.width = width;
  image.height = height;
  image.step = step;
  image.encoding = hyleon::types::kMono16Encoding;
  if (step > 0 && height > 0) {
    image.data.assign(static_cast<size_t>(step) * static_cast<size_t>(height), row_fill);
  }
  for (int32_t row = 0; row < height; row++) {
    for (int32_t column = 0; column < width; column++) {
      const auto index =
          static_cast<size_t>(row) * static_cast<size_t>(width) + static_cast<size_t>(column);
      if (index >= samples.size()) {
        continue;
      }
      const auto value = samples[index];
      const auto offset =
          static_cast<size_t>(row) * static_cast<size_t>(step) + static_cast<size_t>(column) * 2;
      ::hyleon::common::WriteU16At(image.data.data(), offset, value);
    }
  }
  return image;
}

inline hyleon::types::ImageValue ImageFrame(int32_t width, int32_t height, int32_t step,
                                                    std::string encoding, std::string data) {
  hyleon::types::ImageValue image;
  image.width = width;
  image.height = height;
  image.step = step;
  image.encoding = std::move(encoding);
  image.data = std::move(data);
  return image;
}

inline hyleon::types::ImageValue ImageFrame(std::string encoding, std::string data) {
  return ImageFrame(0, 0, 0, std::move(encoding), std::move(data));
}

inline uint16_t ReadMono16(const hyleon::types::ImageValue& image, duckdb::idx_t index) {
  return ::hyleon::common::ReadU16(image.data, static_cast<size_t>(index) * 2);
}

}
