#pragma once

#include <string_view>

namespace duckdb::hyleon::functions::image {

enum class EncodedImageFormat : std::uint8_t { UNKNOWN = 0, JPEG, PNG, WEBP };

EncodedImageFormat SniffEncodedImageFormat(std::string_view data);

const char* EncodedImageMimeType(EncodedImageFormat format);

}
