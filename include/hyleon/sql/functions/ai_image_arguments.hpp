#pragma once

#include "hyleon/sql/functions/ai_internal.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

vector<ImagePayload> ParseAIImageArgument(idx_t max_images, const Value& value);

}
