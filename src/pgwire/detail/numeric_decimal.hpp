#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "hyleon/pgwire/sql_tokens.hpp"

namespace hyleon::pgwire::detail {

struct DecimalLiteral {
  std::string coefficient;
  std::string sql;
  int scale = 0;
  int original_scale = 0;
  int precision = 0;
};

bool DecimalIsNegative(const DecimalLiteral& literal);
std::optional<DecimalLiteral> ReadDecimal(const SqlTokens& tokens, SqlRange range);
std::string ExactRound(const std::string& column, const DecimalLiteral& divisor, int round_scale);

}
