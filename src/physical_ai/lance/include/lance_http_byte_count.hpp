#pragma once

#include <cstdint>

#include "duckdb.hpp"

namespace duckdb {

bool TryParseHttpByteCount(const string& text, uint64_t& out);

}
