#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "hyleon/pgwire/sql_tokens.hpp"

namespace hyleon::pgwire {

SqlText RewriteRoundedNumericDivision(std::string_view sql, const SqlTokens& initial_tokens,
                                      SqlRewriteErrorOutlet failure = nullptr);

std::optional<std::string> RewriteBareNumericCasts(std::string_view sql, const SqlTokens& tokens,
                                                   SqlRewriteErrorOutlet failure = nullptr);

}
