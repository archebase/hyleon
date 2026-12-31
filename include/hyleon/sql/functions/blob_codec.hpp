#pragma once

#include <cstdint>
#include <string>

namespace hyleon::sql {
using namespace ::duckdb;

std::string ZstdCompress(const std::string& input, int32_t level);

std::string ZstdDecompress(const std::string& input);

}
