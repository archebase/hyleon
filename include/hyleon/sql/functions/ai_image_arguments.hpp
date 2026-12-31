#pragma once

#include "sql/functions/ai/ai_internal.hpp"

namespace hyleon::sql {

vector<ImagePayload> ParseAIImageArgument(idx_t max_images, const Value& value);

}
