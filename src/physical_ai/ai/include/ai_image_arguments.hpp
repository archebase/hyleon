#pragma once

#include "ai_internal.hpp"

namespace duckdb {

vector<ImagePayload> ParseAIImageArgument(idx_t max_images, const Value& value);

}
