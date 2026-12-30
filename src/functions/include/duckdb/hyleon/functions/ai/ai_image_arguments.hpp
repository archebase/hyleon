#pragma once

#include "duckdb/hyleon/functions/ai/ai_internal.hpp"

namespace duckdb::hyleon::functions::ai {

vector<ImagePayload> ParseAIImageArgument(idx_t max_images, const Value& value);

}
