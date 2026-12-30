#pragma once

#include <cstdint>
#include <string>

namespace duckdb::hyleon::functions::perception {

std::string ZstdCompress(const std::string& input, int32_t level);

std::string ZstdDecompress(const std::string& input);

}
