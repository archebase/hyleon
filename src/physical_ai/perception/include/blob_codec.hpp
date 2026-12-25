#pragma once

#include <cstdint>
#include <string>

namespace duckdb::physical_ai {

std::string ZstdCompress(const std::string& input, int32_t level);

std::string ZstdDecompress(const std::string& input);

}
