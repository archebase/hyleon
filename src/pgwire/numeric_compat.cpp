#include "numeric_compat.hpp"
#include "numeric_quotient.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/parser/simplified_token.hpp>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_options.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/internal_catalog.hpp"
#include "pgwire/numeric_text.hpp"
#include "sql_tokens.hpp"

namespace hyleon::pgwire {
namespace {

using TokenType = duckdb::SimplifiedTokenType;

std::optional<size_t> SingleOperator(const SqlTokens& tokens, SqlRange range,
                                     std::string_view symbol) {
  std::optional<size_t> found;
  for (size_t i = range.begin; i < range.end; i++) {
    if (tokens.Text(i, "(")) {
      if (tokens.PairAt(i) == SqlTokens::kMissing || tokens.PairAt(i) >= range.end) {
        return std::nullopt;
      }
      i = tokens.PairAt(i);
    } else if (tokens.Text(i, symbol)) {
      if (found) {
        return std::nullopt;
      }
      found = i;
    }
  }
  return found;
}

std::optional<SqlRange> BareNumericInput(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  if (range.end - range.begin >= 3 &&
      (tokens.Word(range.end - 1, "numeric") || tokens.Word(range.end - 1, "decimal")) &&
      tokens.Text(range.end - 2, "::")) {
    return Unwrap(tokens, {range.begin, range.end - 2});
  }
  if (range.end - range.begin < 5 || !tokens.Word(range.begin, "cast") ||
      !tokens.Text(range.begin + 1, "(") || tokens.PairAt(range.begin + 1) != range.end - 1 ||
      !(tokens.Word(range.end - 2, "numeric") || tokens.Word(range.end - 2, "decimal")) ||
      !tokens.Word(range.end - 3, "as")) {
    return std::nullopt;
  }
  return Unwrap(tokens, {range.begin + 2, range.end - 3});
}

std::optional<std::string> SumColumn(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  if (range.end - range.begin < 4 || !tokens.Word(range.begin, "sum") ||
      !tokens.Text(range.begin + 1, "(") || tokens.PairAt(range.begin + 1) != range.end - 1) {
    return std::nullopt;
  }
  std::string column;
  bool identifier = true;
  for (size_t i = range.begin + 2; i < range.end - 1; i++) {
    const auto& token = tokens.items[i];
    if (identifier) {
      if (token.type != TokenType::SIMPLIFIED_TOKEN_IDENTIFIER &&
          token.type != TokenType::SIMPLIFIED_TOKEN_KEYWORD) {
        return std::nullopt;
      }
    } else if (token.text != ".") {
      return std::nullopt;
    }
    column += token.text;
    identifier = !identifier;
  }
  return !column.empty() && !identifier ? std::optional<std::string>(column) : std::nullopt;
}

struct DecimalLiteral {
  std::string coefficient;
  std::string sql;
  int scale = 0;
  int original_scale = 0;
  int precision = 0;
};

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

struct Replacement {
  size_t begin;
  size_t end;
  std::string text;
};

std::string RangeSql(const SqlTokens& tokens, SqlRange range) {
  return {tokens.items[range.begin].text.data(),
          tokens.items[range.end - 1].end - tokens.items[range.begin].begin};
}

bool PureNumericExpression(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  if (range.begin >= range.end || range.end - range.begin > 192) {
    return false;
  }
  int depth = 0;
  for (size_t i = range.begin; i < range.end; i++) {
    if (tokens.Text(i, "$") || tokens.Text(i, "?")) {
      return false;
    }
    if (tokens.Text(i, "(")) {
      depth++;
    }
    if (tokens.Text(i, ")") && --depth < 0) {
      return false;
    }
    if (depth == 0 && tokens.Text(i, ",")) {
      return false;
    }
    for (const char* const word :
         {"select", "with", "over", "distinct", "insert", "update", "delete", "from", "returning",
          "nextval", "current_timestamp", "current_date"}) {
      if (tokens.Word(i, word)) {
        return false;
      }
    }
    if (i + 1 < range.end && tokens.Text(i + 1, "(") &&
        (tokens.items[i].type == TokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
         tokens.items[i].type == TokenType::SIMPLIFIED_TOKEN_KEYWORD)) {
      if (i > range.begin && tokens.Text(i - 1, ".")) {
        return false;
      }
      if (!tokens.Word(i, "sum") && !tokens.Word(i, "coalesce") && !tokens.Word(i, "nullif") &&
          !tokens.Word(i, "filter") && !tokens.Word(i, "in") && !tokens.Word(i, "cast")) {
        return false;
      }
    }
  }
  return depth == 0;
}

std::optional<IntegerOperand> ReadIntegerOperand(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  bool numeric = false;
  if (const auto cast = BareNumericInput(tokens, range)) {
    range = *cast;
    numeric = true;
  }
  if (const auto literal = ReadDecimal(tokens, range)) {
    if (literal->scale != 0 || literal->coefficient.size() > 18 || literal->original_scale > 36) {
      return std::nullopt;
    }
    return IntegerOperand{"CAST(" + literal->sql + " AS DECIMAL(18,0))",
                          std::to_string(literal->original_scale), true};
  }
  if (const auto multiply = SingleOperator(tokens, range, "*")) {
    auto literal = ReadDecimal(tokens, {range.begin, *multiply});
    SqlRange other{*multiply + 1, range.end};
    if (!literal) {
      literal = ReadDecimal(tokens, {*multiply + 1, range.end});
      other = {range.begin, *multiply};
    }
    if (literal && literal->scale == 0 && literal->coefficient.size() <= 18 &&
        literal->original_scale <= 36 && PureNumericExpression(tokens, other)) {
      const auto expression = RangeSql(tokens, other);
      return IntegerOperand{
          CheckedIntegerValue(CheckedIntegerValue(expression) + " * CAST(" + literal->sql +
                              " AS DECIMAL(18,0))"),
          "(" + DecimalScale(expression) + "+" + std::to_string(literal->original_scale) + ")",
          true};
    }
    return std::nullopt;
  }
  if (!PureNumericExpression(tokens, range)) {
    return std::nullopt;
  }
  const auto expression = RangeSql(tokens, range);
  return IntegerOperand{CheckedIntegerValue(expression), DecimalScale(expression), numeric};
}

std::optional<Replacement> MatchExpressionRound(const SqlTokens& tokens, size_t begin) {
  if (!tokens.Word(begin, "round") || (begin > 0 && tokens.Text(begin - 1, ".")) ||
      !tokens.Text(begin + 1, "(") || tokens.PairAt(begin + 1) == SqlTokens::kMissing) {
    return std::nullopt;
  }
  const size_t end = tokens.PairAt(begin + 1);
  const auto comma = SingleOperator(tokens, {begin + 2, end}, ",");
  if (!comma) {
    return std::nullopt;
  }
  const auto precision = Unwrap(tokens, {*comma + 1, end});
  if (precision.end != precision.begin + 1 || tokens.items[precision.begin].text.size() != 1 ||
      tokens.items[precision.begin].text[0] < '0' || tokens.items[precision.begin].text[0] > '2') {
    return std::nullopt;
  }
  const auto input = BareNumericInput(tokens, {begin + 2, *comma});
  if (!input) {
    return std::nullopt;
  }
  const auto divide = SingleOperator(tokens, *input, "/");
  if (!divide) {
    return std::nullopt;
  }
  const auto left = ReadIntegerOperand(tokens, {input->begin, *divide});
  const auto right = ReadIntegerOperand(tokens, {*divide + 1, input->end});
  if (!left || !right || !(left->numeric || right->numeric)) {
    return std::nullopt;
  }
  return Replacement{
      tokens.items[begin].begin, tokens.items[end].end,
      ExactIntegerQuotient(*left, *right, tokens.items[precision.begin].text[0] - '0')};
}

std::optional<std::string> CountDivisor(const SqlTokens& tokens, SqlRange range) {
  const SqlRange outer = Unwrap(tokens, range);
  range = outer;
  for (;;) {
    if (range.begin >= range.end) {
      return std::nullopt;
    }
    if (tokens.Word(range.begin, "count") && tokens.Text(range.begin + 1, "(") &&
        tokens.PairAt(range.begin + 1) == range.end - 1) {
      return RangeSql(tokens, outer);
    }
    if (!tokens.Word(range.begin, "nullif") || !tokens.Text(range.begin + 1, "(") ||
        tokens.PairAt(range.begin + 1) != range.end - 1) {
      return std::nullopt;
    }
    const auto comma = SingleOperator(tokens, {range.begin + 2, range.end - 1}, ",");
    if (!comma) {
      return std::nullopt;
    }
    const auto zero = Unwrap(tokens, {*comma + 1, range.end - 1});
    if (zero.end != zero.begin + 1 || !tokens.Text(zero.begin, "0")) {
      return std::nullopt;
    }
    range = Unwrap(tokens, {range.begin + 2, *comma});
  }
}

std::optional<Replacement> MatchChainedRound(const SqlTokens& tokens, size_t begin) {
  if (!tokens.Word(begin, "round") || (begin > 0 && tokens.Text(begin - 1, ".")) ||
      !tokens.Text(begin + 1, "(") || tokens.PairAt(begin + 1) == SqlTokens::kMissing) {
    return std::nullopt;
  }
  const size_t end = tokens.PairAt(begin + 1);
  const auto comma = SingleOperator(tokens, {begin + 2, end}, ",");
  if (!comma) {
    return std::nullopt;
  }
  const auto precision = Unwrap(tokens, {*comma + 1, end});
  const auto input = BareNumericInput(tokens, {begin + 2, *comma});
  if (!input || precision.end != precision.begin + 1 ||
      tokens.items[precision.begin].text.size() != 1 ||
      tokens.items[precision.begin].text[0] < '0' || tokens.items[precision.begin].text[0] > '2') {
    return std::nullopt;
  }
  std::vector<size_t> divisions;
  for (size_t i = input->begin; i < input->end; i++) {
    if (tokens.Text(i, "(") && tokens.PairAt(i) != SqlTokens::kMissing) {
      i = tokens.PairAt(i);
    } else if (tokens.Text(i, "/")) {
      divisions.push_back(i);
    }
  }
  if (divisions.size() != 2 || !PureNumericExpression(tokens, {input->begin, divisions[0]})) {
    return std::nullopt;
  }
  const auto divisor = ReadDecimal(tokens, {divisions[0] + 1, divisions[1]});
  const auto count = CountDivisor(tokens, {divisions[1] + 1, input->end});
  if (!divisor || !count || divisor->scale != 0 || divisor->original_scale > 8 ||
      divisor->coefficient == "0" || divisor->coefficient.size() > 18) {
    return std::nullopt;
  }
  const auto maximum_count = 999999999999999999ULL / std::stoull(divisor->coefficient);
  return Replacement{
      tokens.items[begin].begin, tokens.items[end].end,
      ReplacePreservingComments(
          tokens, {tokens.items[begin].begin, tokens.items[end].end},
          {{input->begin, divisions[0]}, {divisions[1] + 1, input->end}},
          BoundedChainedRound({.numerator = RangeSql(tokens, {input->begin, divisions[0]}),
                               .count = *count,
                               .divisor = divisor->sql,
                               .maximum_count = std::to_string(maximum_count),
                               .divisor_scale = divisor->original_scale,
                               .round_scale = tokens.items[precision.begin].text[0] - '0'}))};
}

bool QuotientExpressionStart(const SqlTokens& tokens, size_t begin) {
  if (begin == 0) {
    return true;
  }
  if (tokens.Text(begin - 1, "+") || tokens.Text(begin - 1, "-")) {
    size_t sign = begin - 1;
    while (sign > 0 && (tokens.Text(sign - 1, "+") || tokens.Text(sign - 1, "-"))) {
      sign--;
    }
    if (sign == 0) {
      return true;
    }
    const size_t prior = sign - 1;
    if (tokens.Text(prior, ")")) {
      for (size_t i = 0; i < prior; i++) {
        if (tokens.Text(i, "(") && tokens.PairAt(i) == prior && i > 0 &&
            tokens.Word(i - 1, "operator")) {
          return false;
        }
      }
      return true;
    }
    if (tokens.Text(prior, "]") ||
        tokens.items[prior].type == TokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
        tokens.items[prior].type == TokenType::SIMPLIFIED_TOKEN_NUMERIC_CONSTANT ||
        tokens.items[prior].type == TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT) {
      return true;
    }
    return QuotientExpressionStart(tokens, sign);
  }
  for (const char* const delimiter : {"(", ",", "=", "<", ">", "<=", ">=", "<>", "!="}) {
    if (tokens.Text(begin - 1, delimiter)) {
      return true;
    }
  }
  return std::ranges::any_of(
      std::initializer_list<const char*>{"select", "then", "else", "when", "where", "having", "by",
                                         "and", "or"},
      [&tokens, begin](const char* keyword) { return tokens.Word(begin - 1, keyword); });
}

bool AtomicNumericCast(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  if (tokens.Word(range.begin, "cast") && tokens.Text(range.begin + 1, "(") &&
      tokens.PairAt(range.begin + 1) == range.end - 1) {
    return BareNumericInput(tokens, range).has_value();
  }
  if (range.end - range.begin < 3 || !tokens.Text(range.end - 2, "::") ||
      !(tokens.Word(range.end - 1, "numeric") || tokens.Word(range.end - 1, "decimal"))) {
    return false;
  }
  range.end -= 2;
  if (tokens.Text(range.begin, "(") && tokens.PairAt(range.begin) == range.end - 1) {
    return true;
  }
  if (range.begin + 1 < range.end && tokens.Text(range.begin + 1, "(")) {
    const size_t close = tokens.PairAt(range.begin + 1);
    if (close == range.end - 1) {
      return true;
    }
    return close != SqlTokens::kMissing && close + 2 < range.end &&
           tokens.Word(close + 1, "filter") && tokens.Text(close + 2, "(") &&
           tokens.PairAt(close + 2) == range.end - 1;
  }
  if (range.end == range.begin + 1 &&
      (tokens.items[range.begin].type == TokenType::SIMPLIFIED_TOKEN_NUMERIC_CONSTANT ||
       tokens.items[range.begin].type == TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT)) {
    return true;
  }
  bool name = true;
  for (size_t i = range.begin; i < range.end; i++) {
    if (name) {
      if (tokens.items[i].type != TokenType::SIMPLIFIED_TOKEN_IDENTIFIER &&
          tokens.items[i].type != TokenType::SIMPLIFIED_TOKEN_KEYWORD) {
        return false;
      }
    } else if (!tokens.Text(i, ".")) {
      return false;
    }
    name = !name;
  }
  return !name;
}

std::optional<Replacement> MatchUnroundedQuotient(const SqlTokens& tokens, size_t begin) {
  if (!QuotientExpressionStart(tokens, begin)) {
    return std::nullopt;
  }
  const size_t limit = std::min(tokens.items.size(), begin + 192);
  for (size_t divide = begin + 1; divide < limit; divide++) {
    if (!tokens.Text(divide, "/")) {
      continue;
    }
    const auto cast = BareNumericInput(tokens, {begin, divide});
    if (!cast || !AtomicNumericCast(tokens, {begin, divide})) {
      continue;
    }
    size_t end = divide + 2;
    if (tokens.Text(divide + 1, "-") || tokens.Text(divide + 1, "+")) {
      end++;
    }
    if (end > tokens.items.size()) {
      continue;
    }
    const auto literal = ReadDecimal(tokens, {divide + 1, end});
    if (!literal || literal->scale != 0 ||
        (end < tokens.items.size() && (tokens.Text(end, "/") || tokens.Text(end, "*") ||
                                       tokens.Text(end, "+") || tokens.Text(end, "-")))) {
      continue;
    }
    const auto left = ReadIntegerOperand(tokens, {begin, divide});
    const auto right = ReadIntegerOperand(tokens, {divide + 1, end});
    if (!left || !right) {
      continue;
    }
    return Replacement{tokens.items[begin].begin, tokens.items[end - 1].end,
                       ExactIntegerQuotient(*left, *right, std::nullopt)};
  }
  return std::nullopt;
}

std::optional<Replacement> MatchSumProjection(const SqlTokens& tokens, size_t begin) {
  if (!QuotientExpressionStart(tokens, begin) || !tokens.Word(begin, "sum") ||
      !tokens.Text(begin + 1, "(") || tokens.PairAt(begin + 1) == SqlTokens::kMissing) {
    return std::nullopt;
  }
  size_t divide = tokens.PairAt(begin + 1) + 1;
  if (tokens.Word(divide, "filter") && tokens.Text(divide + 1, "(") &&
      tokens.PairAt(divide + 1) != SqlTokens::kMissing) {
    divide = tokens.PairAt(divide + 1) + 1;
  }
  if (!tokens.Text(divide, "/") || !PureNumericExpression(tokens, {begin, divide})) {
    return std::nullopt;
  }
  size_t end = divide + 2;
  if (tokens.Text(divide + 1, "+") || tokens.Text(divide + 1, "-")) {
    end++;
  }
  if (end + 2 >= tokens.items.size() || !tokens.Word(end, "as") ||
      !(tokens.Word(end + 2, "from") || tokens.Text(end + 2, ","))) {
    return std::nullopt;
  }
  const auto divisor = ReadDecimal(tokens, {divide + 1, end});
  if (!divisor || divisor->scale != 0 || divisor->coefficient.size() > 18 ||
      divisor->original_scale > 38) {
    return std::nullopt;
  }
  return Replacement{
      tokens.items[begin].begin, tokens.items[end - 1].end,
      ReplacePreservingComments(
          tokens, {tokens.items[begin].begin, tokens.items[end - 1].end}, {{begin, divide}},
          hyleon::internal::HelperFunctionSql("__hyleon_sum_numeric_quotient") + "((" +
              RangeSql(tokens, {begin, divide}) + "), CAST(" + divisor->sql +
              " AS DECIMAL(18,0)), " + std::to_string(divisor->original_scale) + ")")};
}

std::optional<std::string> IntegralTextOperand(const SqlTokens& tokens, SqlRange range) {
  range = Unwrap(tokens, range);
  if (range.begin >= range.end) {
    return std::nullopt;
  }
  if (range.end == range.begin + 1 &&
      (tokens.items[range.begin].type == TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT ||
       tokens.Word(range.begin, "null"))) {
    return std::string(tokens.items[range.begin].text);
  }
  size_t position = range.begin;
  bool expect_name = true;
  while (position < range.end) {
    if (expect_name) {
      const auto type = tokens.items[position].type;
      if (type != TokenType::SIMPLIFIED_TOKEN_IDENTIFIER &&
          type != TokenType::SIMPLIFIED_TOKEN_KEYWORD) {
        return std::nullopt;
      }
    } else if (!tokens.Text(position, ".")) {
      break;
    }
    expect_name = !expect_name;
    position++;
  }
  if (expect_name) {
    return std::nullopt;
  }
  if (position < range.end) {
    if (!tokens.Text(position, "->>") || position + 2 != range.end ||
        tokens.items[position + 1].type != TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT) {
      return std::nullopt;
    }
  }
  std::string result;
  for (size_t i = range.begin; i < range.end; i++) {
    if (!result.empty()) {
      result += " ";
    }
    result += tokens.items[i].text;
  }
  return result;
}

std::optional<Replacement> MatchIntegralDifference(const SqlTokens& tokens, size_t begin) {
  if (!tokens.Text(begin, "(") || tokens.PairAt(begin) == SqlTokens::kMissing) {
    return std::nullopt;
  }
  if (begin > 0 && (tokens.items[begin - 1].type == TokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
                    tokens.Word(begin - 1, "cast") || tokens.Word(begin - 1, "coalesce") ||
                    tokens.Word(begin - 1, "greatest") || tokens.Word(begin - 1, "least"))) {
    return std::nullopt;
  }
  const size_t close = tokens.PairAt(begin);
  if (!tokens.Text(close + 1, "/")) {
    return std::nullopt;
  }
  const SqlRange inside = Unwrap(tokens, {begin, close + 1});
  const auto minus = SingleOperator(tokens, inside, "-");
  if (!minus) {
    return std::nullopt;
  }
  const auto left = BareNumericInput(tokens, {inside.begin, *minus});
  const auto right = BareNumericInput(tokens, {*minus + 1, inside.end});
  if (!left || !right) {
    return std::nullopt;
  }
  const auto a = IntegralTextOperand(tokens, *left);
  const auto b = IntegralTextOperand(tokens, *right);
  if (!a || !b) {
    return std::nullopt;
  }
  const size_t divisor_begin = close + 2;
  if (divisor_begin >= tokens.items.size()) {
    return std::nullopt;
  }
  size_t end = divisor_begin + 1;
  if (tokens.Text(divisor_begin, "(")) {
    if (tokens.PairAt(divisor_begin) == SqlTokens::kMissing) {
      return std::nullopt;
    }
    end = tokens.PairAt(divisor_begin) + 1;
  }
  const auto divisor = ReadDecimal(tokens, {divisor_begin, end});
  if (!divisor || DecimalIsNegative(*divisor) || divisor->scale != 0 ||
      divisor->coefficient.size() > 10 || divisor->coefficient.front() != '1' ||
      divisor->coefficient.find_first_not_of('0', 1) != std::string::npos ||
      tokens.Text(end, "^") || tokens.Text(end, "::")) {
    return std::nullopt;
  }
  const size_t scale = divisor->coefficient.size() - 1;
  std::string text = "decimal_division(CAST((" +
                     hyleon::internal::HelperFunctionSql("__hyleon_integral_numeric") + "((";
  text.append(*a)
      .append(")) - ")
      .append(hyleon::internal::HelperFunctionSql("__hyleon_integral_numeric"))
      .append("((")
      .append(*b);
  text.append("))) AS DECIMAL(").append(std::to_string(38 - scale));
  text.append(",0)), CAST(").append(divisor->sql).append(" AS DECIMAL(");
  text.append(std::to_string(divisor->precision)).append(",0)), ");
  text.append(std::to_string(scale)).append(")");
  return Replacement{
      tokens.items[begin].begin, tokens.items[end - 1].end,
      ReplacePreservingComments(tokens, {tokens.items[begin].begin, tokens.items[end - 1].end}, {},
                                std::move(text))};
}

std::optional<Replacement> Match(const SqlTokens& tokens, size_t begin) {
  if (!tokens.Word(begin, "round") || (begin > 0 && tokens.Text(begin - 1, ".")) ||
      !tokens.Text(begin + 1, "(") || tokens.PairAt(begin + 1) == SqlTokens::kMissing) {
    return std::nullopt;
  }
  const size_t end = tokens.PairAt(begin + 1);
  const auto comma = SingleOperator(tokens, {begin + 2, end}, ",");
  if (!comma) {
    return std::nullopt;
  }
  const SqlRange precision = Unwrap(tokens, {*comma + 1, end});
  if (precision.end != precision.begin + 1 ||
      tokens.items[precision.begin].type != TokenType::SIMPLIFIED_TOKEN_NUMERIC_CONSTANT ||
      tokens.items[precision.begin].text.size() != 1 ||
      tokens.items[precision.begin].text[0] < '0' || tokens.items[precision.begin].text[0] > '2') {
    return std::nullopt;
  }
  const auto cast = BareNumericInput(tokens, {begin + 2, *comma});
  if (!cast) {
    return std::nullopt;
  }
  const auto divide = SingleOperator(tokens, *cast, "/");
  if (!divide) {
    return std::nullopt;
  }
  const auto column = SumColumn(tokens, {cast->begin, *divide});
  const auto divisor = ReadDecimal(tokens, {*divide + 1, cast->end});
  if (!column || !divisor) {
    return std::nullopt;
  }
  const auto expression =
      ExactRound(*column, *divisor, tokens.items[precision.begin].text[0] - '0');
  return Replacement{
      tokens.items[begin].begin, tokens.items[end].end,
      ReplacePreservingComments(tokens, {tokens.items[begin].begin, tokens.items[end].end}, {},
                                expression)};
}

}

SqlText RewriteRoundedNumericDivision(std::string_view sql, const SqlTokens& initial_tokens,
                                      SqlRewriteErrorOutlet failure) {
  if (!ContainsFold(sql, "numeric") && !ContainsFold(sql, "decimal")) {
    return {};
  }
  SqlTokens tokens = initial_tokens;
  if (!IsSingleSelectSql(tokens)) {
    return {};
  }
  if (tokens.items.size() <= 4096) {
    try {
      duckdb::ParserOptions options = duckdb::ParserOptions::Builtin();
      options.max_expression_depth = 1000000;
      duckdb::Parser parser(options);
      parser.ParseQuery(std::string(sql));
      if (parser.statements.size() != 1 ||
          parser.statements[0]->type != duckdb::StatementType::SELECT_STATEMENT) {
        return {};
      }
    } catch (const duckdb::Exception&) {
      return {};
    }
  }
  std::string normalized;
  size_t normalized_copied = 0;
  for (size_t i = 0; i < tokens.items.size(); i++) {
    if (tokens.items[i].begin < normalized_copied) {
      continue;
    }
    const auto difference = MatchIntegralDifference(tokens, i);
    if (difference) {
      normalized.append(sql.substr(normalized_copied, difference->begin - normalized_copied));
      normalized += difference->text;
      normalized_copied = difference->end;
    }
  }
  SqlText staged;
  if (normalized_copied != 0) {
    normalized.append(sql.substr(normalized_copied));
    staged = SqlText(std::move(normalized), SqlBrackets::kParenthesesAndSquares);
  }
  const std::string_view input = staged.empty() ? sql : std::string_view(staged.sql());
  const SqlTokens& stage = staged.empty() ? tokens : staged.tokens();
  std::string result;
  size_t copied = 0;
  for (size_t i = 0; i < stage.items.size(); i++) {
    if (stage.items[i].begin < copied) {
      continue;
    }
    auto replacement = Match(stage, i);
    if (!replacement) {
      replacement = MatchExpressionRound(stage, i);
    }
    if (!replacement) {
      replacement = MatchChainedRound(stage, i);
    }
    if (!replacement) {
      replacement = MatchUnroundedQuotient(stage, i);
    }
    if (!replacement) {
      replacement = MatchSumProjection(stage, i);
    }
    if (!replacement) {
      continue;
    }
    result.append(input.substr(copied, replacement->begin - copied));
    result += replacement->text;
    copied = replacement->end;
  }
  result.append(input.substr(copied));
  SqlText rewritten(std::move(result), SqlBrackets::kParenthesesAndSquares);
  SqlRewriteError cast_failure;
  std::optional<std::string> casts =
      RewriteBareNumericCasts(rewritten.sql(), rewritten.tokens(), &cast_failure);
  if (cast_failure.has_value()) {
    if (copied == 0 && normalized_copied == 0) {
      ReportRewriteFailure(failure, "bare numeric cast nesting exceeds the compatibility limit",
                           cast_failure->sqlstate);
    } else {
      ReportRewriteFailure(failure, cast_failure->message, cast_failure->sqlstate);
    }
    return {};
  }
  if (copied == 0 && normalized_copied == 0 && !casts) {
    return {};
  }
  if (!casts) {
    return rewritten;
  }
  auto text = std::make_unique<std::string>(std::move(*casts));
  SqlTokens tokens_of_casts = TokenizeSql(*text, SqlBrackets::kParenthesesAndSquares);
  return {std::move(text), std::move(tokens_of_casts)};
}

}
