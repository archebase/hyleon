#include "duckdb/hyleon/functions/image/image_format.hpp"

#include <string_view>

#include "hyleon/common/bytes/little_endian.hpp"
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::image {

namespace {

constexpr std::string_view kPngSignature("\x89PNG\r\n\x1a\n", 8);

}

EncodedImageFormat SniffEncodedImageFormat(std::string_view data) {
  if (HasPrefix(data, std::string_view("\xFF\xD8\xFF", 3))) {
    return EncodedImageFormat::JPEG;
  }
  if (HasPrefix(data, kPngSignature)) {
    return EncodedImageFormat::PNG;
  }
  if (HasPrefix(data, std::string_view("RIFF", 4)) && data.size() >= 12 &&
      data.compare(8, 4, "WEBP") == 0) {
    return EncodedImageFormat::WEBP;
  }
  return EncodedImageFormat::UNKNOWN;
}

const char* EncodedImageMimeType(EncodedImageFormat format) {
  switch (format) {
    case EncodedImageFormat::JPEG:
      return "image/jpeg";
    case EncodedImageFormat::PNG:
      return "image/png";
    case EncodedImageFormat::WEBP:
      return "image/webp";
    case EncodedImageFormat::UNKNOWN:
      break;
  }
  return "";
}

}
