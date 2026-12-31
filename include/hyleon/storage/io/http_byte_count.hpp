#pragma once

#include <cstdint>

#include "duckdb.hpp"

namespace hyleon::storage {

using std::string;

bool TryParseHttpByteCount(const string& text, uint64_t& out);

}
