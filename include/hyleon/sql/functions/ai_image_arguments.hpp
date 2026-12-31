#pragma once

#include "hyleon/sql/functions/ai.hpp"

namespace hyleon::sql {

using duckdb::idx_t;
using duckdb::Value;
using duckdb::vector;

vector<ImagePayload> ParseAIImageArgument(idx_t max_images, const Value& value);

}
