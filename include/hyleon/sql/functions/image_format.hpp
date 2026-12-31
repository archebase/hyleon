#pragma once

#include <cstdint>
#include <string_view>

namespace hyleon::sql {

enum class EncodedImageFormat : std::uint8_t { UNKNOWN = 0, JPEG, PNG, WEBP };

EncodedImageFormat SniffEncodedImageFormat(std::string_view data);

const char* EncodedImageMimeType(EncodedImageFormat format);

}
