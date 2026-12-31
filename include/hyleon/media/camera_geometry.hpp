#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/typedefs.hpp"
#include "hyleon/types/hyleon_types.hpp"

namespace hyleon::media {

using duckdb::idx_t;
using duckdb::InvalidInputException;
using hyleon::types::ImageValue;
using hyleon::types::kMono16Encoding;
using hyleon::types::Mono16View;
using hyleon::types::RequireDoubleCount;
using hyleon::types::RequirePositiveImageShape;
using std::string;

[[nodiscard]] inline bool IsMono16Image(const ImageValue& image) {
  return image.encoding == kMono16Encoding;
}

[[nodiscard]] inline Mono16View RequireMono16Image(const ImageValue& image, const char* what,
                                                   const char* encoding) {
  if (!IsMono16Image(image)) {
    throw InvalidInputException("%s must be mono16, %s encoding given", what, encoding);
  }
  return Mono16View(image);
}

[[nodiscard]] inline ImageValue MakeMono16Image(int32_t width, int32_t height, idx_t plane_bytes) {
  ImageValue image;
  image.width = width;
  image.height = height;
  image.step = width * 2;
  image.encoding = kMono16Encoding;
  image.data.resize(plane_bytes);
  return image;
}

[[nodiscard]] inline ImageValue MakeMono16Image(int32_t width, int32_t height, string plane) {
  ImageValue image = MakeMono16Image(width, height, plane.size());
  image.data = std::move(plane);
  return image;
}

struct PinholeIntrinsics {
  double focal_x;
  double focal_y;
  double center_x;
  double center_y;
};

class CameraIntrinsicsBlock {
public:
  explicit CameraIntrinsicsBlock(std::span<const double, 9> values) : values_(values) {}

  [[nodiscard]] std::span<const double, 9> Span() const {
    return values_;
  }

  [[nodiscard]] double operator[](idx_t index) const {
    return values_[index];
  }

private:
  std::span<const double, 9> values_;
};

inline CameraIntrinsicsBlock RequireCameraIntrinsics(const std::vector<double>& k,
                                                     const char* what) {
  RequireDoubleCount(k.size(), 9, what);
  return CameraIntrinsicsBlock(std::span<const double, 9>(k.data(), 9));
}

inline PinholeIntrinsics ReadPinholeIntrinsics(const std::vector<double>& k) {
  const auto values = RequireCameraIntrinsics(k, "camera k");
  return {values[0], values[4], values[2], values[5]};
}

inline void RequireFiniteValue(double value, const char* what) {
  if (!std::isfinite(value)) {
    throw InvalidInputException("%s must be a finite number", what);
  }
}

class NonFiniteValueError : public std::invalid_argument {
public:
  NonFiniteValueError(const char* what, idx_t index)
      : std::invalid_argument(
            InvalidInputException("%s must be finite, index %llu is not", what, index).what()) {}
};

[[noreturn]] inline void ThrowNonFiniteValues(const char* what, idx_t index) {
  throw NonFiniteValueError(what, index);
}

inline std::span<const double> RequireFiniteValues(std::span<const double> values,
                                                   const char* what) {
  for (idx_t index = 0; index < values.size(); index++) {
    if (!std::isfinite(values[index])) {
      ThrowNonFiniteValues(what, index);
    }
  }
  return values;
}

inline std::span<const double> RequireFiniteValues(const std::vector<double>& values,
                                                   const char* what) {
  return RequireFiniteValues(std::span<const double>(values), what);
}

inline void ImageShapeOf(const ImageValue& image, const char* what) {
  RequirePositiveImageShape(image.width, image.height, what);
}

inline void RequireSameImageShape(const ImageValue& left, const ImageValue& right,
                                  const char* what) {
  if (left.width != right.width || left.height != right.height) {
    throw InvalidInputException("%s must share a size, got %d x %d and %d x %d", what, left.width,
                                left.height, right.width, right.height);
  }
}

inline double Norm3(double x, double y, double z) {
  return std::sqrt(x * x + y * y + z * z);
}

inline void Transpose3(std::span<const double, 9> source, std::span<double, 9> out) {
  for (int row = 0; row < 3; row++) {
    for (int column = 0; column < 3; column++) {
      out[row * 3 + column] = source[column * 3 + row];
    }
  }
}

struct Projection3x3 {
  std::array<double, 9> values;

  [[nodiscard]] std::span<const double, 9> Span() const {
    return {values};
  }
};

inline Projection3x3 ProjectionBlock(std::span<const double, 12> p) {
  return {{p[0], p[1], p[2], p[4], p[5], p[6], p[8], p[9], p[10]}};
}

inline Projection3x3 ProjectionBlock(const std::vector<double>& p) {
  return ProjectionBlock(std::span<const double, 12>(RequireFiniteValues(p, "p").data(), 12));
}

}
