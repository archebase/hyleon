#pragma once

#include <cstdint>

#include "duckdb.hpp"

namespace duckdb::hyleon::storage::lance::dataset {

bool TryParseHttpByteCount(const string& text, uint64_t& out);

}
