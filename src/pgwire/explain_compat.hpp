#pragma once

#include <cstddef>
#include <optional>

#include "sql_tokens.hpp"

namespace hyleon::pgwire {

std::optional<size_t> ExplainedSelectOffset(const SqlTokens& tokens);

}
