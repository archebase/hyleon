#include "../detail/numeric_decimal.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <duckdb/parser/simplified_token.hpp>
#include <utility>

namespace hyleon::pgwire::detail {

using TokenType = duckdb::SimplifiedTokenType;

using namespace ::hyleon::common::text;

int DecimalPrecision(std::string_view coefficient, int scale) {
  return std::max(static_cast<int>(coefficient.size()), scale);
}

bool DecimalIsNegative(const DecimalLiteral& literal) {
  return !literal.sql.empty() && literal.sql.front() == '-';
}

std::string RenderDecimalSql(std::string_view coefficient, int scale, bool negative) {
  std::string text;
  if (negative) {
    text.push_back('-');
  }
  if (scale == 0) {
    text += coefficient;
  } else if (coefficient.size() > static_cast<size_t>(scale)) {
    const size_t split = coefficient.size() - static_cast<size_t>(scale);
    text += coefficient.substr(0, split);
    text.push_back('.');
    text += coefficient.substr(split);
  } else {
    text += "0.";
    text.append(static_cast<size_t>(scale) - coefficient.size(), '0');
    text += coefficient;
  }
  return text;
}

std::optional<DecimalLiteral> ReadDecimal(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  bool negative = false;
  if (range.begin < range.end && (tokens.Text(range.begin, "-") || tokens.Text(range.begin, "+"))) {
    negative = tokens.Text(range.begin, "-");
    range.begin++;
  }
  if (range.end != range.begin + 1 ||
      tokens.items[range.begin].type != TokenType::SIMPLIFIED_TOKEN_NUMERIC_CONSTANT) {
    return std::nullopt;
  }
  const std::string text(tokens.items[range.begin].text);
  const size_t point = text.find('.');
  if (point == std::string::npos || text.size() > 100 ||
      text.find('.', point + 1) != std::string::npos) {
    return std::nullopt;
  }
  DecimalLiteral value;
  value.original_scale = static_cast<int>(text.size() - point - 1);
  value.scale = value.original_scale;
  for (const char character : text) {
    if (character == '.') {
      continue;
    }
    if (!IsDecimalDigit(character)) {
      return std::nullopt;
    }
    value.coefficient.push_back(character);
  }
  while (value.scale > 0 && !value.coefficient.empty() && value.coefficient.back() == '0') {
    value.coefficient.pop_back();
    value.scale--;
  }
  const size_t first = value.coefficient.find_first_not_of('0');
  if (first == std::string::npos) {
    return std::nullopt;
  }
  value.coefficient.erase(0, first);
  value.precision = DecimalPrecision(value.coefficient, value.scale);
  value.sql = RenderDecimalSql(value.coefficient, value.scale, negative);
  return value;
}

std::string AddOne(std::string digits) {
  for (size_t i = digits.size(); i > 0; i--) {
    if (digits[i - 1] != '9') {
      digits[i - 1]++;
      return digits;
    }
    digits[i - 1] = '0';
  }
  return "1" + digits;
}

std::string CeilPowerOfTen(const std::string& coefficient, int exponent) {
  if (exponent >= 0) {
    return coefficient + std::string(static_cast<size_t>(exponent), '0');
  }
  const auto remove = static_cast<size_t>(-exponent);
  if (remove >= coefficient.size()) {
    return "1";
  }
  const size_t keep = coefficient.size() - remove;
  std::string result = coefficient.substr(0, keep);
  if (coefficient.find_first_not_of('0', keep) != std::string::npos) {
    result = AddOne(std::move(result));
  }
  return result;
}

std::string SmallerInteger(const std::string& left, const std::string& right) {
  return left.size() < right.size() || (left.size() == right.size() && left < right) ? left : right;
}

int DecimalWidthTier(int width) {
  if (width <= 4) {
    return 0;
  }
  if (width <= 9) {
    return 1;
  }
  if (width <= 18) {
    return 2;
  }
  return 3;
}

std::string RoundedDecimalLiteral(const std::string& scaled, int scale) {
  if (scale == 0) {
    return "CAST(" + scaled + " AS DECIMAL(38,0))";
  }
  const std::string magnitude = "ABS(" + scaled + ")";
  const std::string digits = "CAST(" + magnitude + " AS VARCHAR)";
  const std::string threshold = scale == 1 ? "10" : "100";
  const std::string padding = scale == 1 ? "1" : "2";
  const std::string tail = std::to_string(scale - 1);
  const std::string body = "CASE WHEN " + magnitude + "<" + threshold + " THEN '0.'||lpad(" +
                           digits + "," + padding + ",'0') ELSE substr(" + digits + ",1,length(" +
                           digits + ")-" + padding + ")||'.'||substr(" + digits + ",length(" +
                           digits + ")-" + tail + "," + padding + ") END";
  return "CAST(CASE WHEN (" + scaled + ")<0 THEN '-' ELSE '' END||" + body + " AS DECIMAL(38," +
         std::to_string(scale) + "))";
}

std::string ExactSumRound(const std::string& sum, const DecimalLiteral& divisor, int round_scale) {
  const int scale = static_cast<int>(divisor.coefficient.size()) + round_scale + 1;
  const int width = 38 - divisor.scale - scale;
  const std::string result_type = "DECIMAL(38," + std::to_string(round_scale) + ")";
  if (width < 1 || scale > 38 || divisor.precision > 38) {
    return "CAST(error('PG rounded numeric division exceeds exact DECIMAL precision') AS " +
           result_type + ")";
  }
  std::string limit = "1";
  limit.append(static_cast<size_t>(width), '0');
  if (divisor.original_scale < scale) {
    const int remaining = 16 - scale;
    const int groups = remaining >= 0 ? remaining / 4 : -((-remaining + 3) / 4);
    const int integer_digits = 4 * (groups + 1);
    limit =
        SmallerInteger(limit, CeilPowerOfTen(divisor.coefficient, integer_digits - divisor.scale));
  }
  std::string exact;
  if (DecimalWidthTier(width) < DecimalWidthTier(divisor.precision)) {
    const std::string denominator = "CAST('" + divisor.coefficient + "' AS HUGEINT)";
    const std::string power = "CAST('1" +
                              std::string(static_cast<size_t>(divisor.scale + round_scale), '0') +
                              "' AS HUGEINT)";
    const std::string scaled = "(ABS(CAST((" + sum + ") AS HUGEINT))*" + power + ")";
    const std::string quotient = "((" + scaled + "//" + denominator + ")+CASE WHEN ((" + scaled +
                                 "%" + denominator + ")*2)>=" + denominator + " THEN 1 ELSE 0 END)";
    const bool negative_divisor = DecimalIsNegative(divisor);
    const std::string negative_condition =
        negative_divisor ? ("(" + sum + ")>0") : ("(" + sum + ")<0");
    const std::string signed_quotient =
        "(CASE WHEN " + negative_condition + " THEN -" + quotient + " ELSE " + quotient + " END)";
    exact = RoundedDecimalLiteral(signed_quotient, round_scale);
  } else {
    exact = "ROUND(decimal_division(CAST(" + sum + " AS DECIMAL(" + std::to_string(width) +
            ",0)), CAST(" + divisor.sql + " AS DECIMAL(" + std::to_string(divisor.precision) + "," +
            std::to_string(divisor.scale) + ")), " + std::to_string(scale) + "), " +
            std::to_string(round_scale) + ")";
  }
  return "(CASE WHEN " + sum + " IS NULL THEN CAST(NULL AS " + result_type + ") WHEN " + sum +
         " <= -" + limit + " OR " + sum + " >= " + limit +
         " THEN error('PG rounded numeric division exceeds the verified precision range') ELSE " +
         exact + " END)";
}

DecimalLiteral TickDivisor(const DecimalLiteral& divisor) {
  DecimalLiteral result = divisor;
  result.coefficient.append(9, '0');
  result.precision = DecimalPrecision(result.coefficient, result.scale);
  result.sql = RenderDecimalSql(result.coefficient, result.scale, DecimalIsNegative(divisor));
  return result;
}

std::string ExactRound(const std::string& column, const DecimalLiteral& divisor, int round_scale) {
  const std::string integer = "TRY_CAST(" + column + " AS BIGINT)";
  const std::string invalid_integer = "COUNT(*) FILTER (WHERE " + column + " IS NOT NULL AND (" +
                                      integer + " IS NULL OR CAST(" + integer +
                                      " AS DECIMAL(38,0)) <> " + column + "))";
  const std::string decimal = "TRY_CAST(" + column + " AS DECIMAL(31,9))";
  const std::string ticks =
      "(CASE WHEN " + decimal +
      " BETWEEN -9223372036.854775808 AND 9223372036.854775807 THEN TRY_CAST(" + decimal +
      " * 1000000000 AS BIGINT) ELSE NULL::BIGINT END)";
  const std::string invalid_ticks = "COUNT(*) FILTER (WHERE " + column + " IS NOT NULL AND (" +
                                    decimal + " IS NULL OR " + decimal + " <> " + column + " OR " +
                                    ticks + " IS NULL))";
  const std::string type = "typeof(ANY_VALUE(" + column + "))";
  std::string result = "(CASE WHEN " + type + " NOT IN ('SMALLINT','INTEGER','BIGINT') AND " +
                       type +
                       " NOT LIKE 'DECIMAL%' THEN error('PG rounded numeric division requires a "
                       "signed integer SUM input or checked DECIMAL input') WHEN " +
                       invalid_integer + " = 0 THEN ";
  result += ExactSumRound("SUM(" + integer + ")", divisor, round_scale);
  result += " WHEN ";
  result += invalid_ticks;
  result += " = 0 THEN ";
  result += ExactSumRound("SUM(" + ticks + ")", TickDivisor(divisor), round_scale);
  result +=
      " ELSE error('PG rounded numeric division requires lossless bounded DECIMAL ticks') END)";
  return result;
}

}
