#include "detail/json_compat.hpp"

#include <algorithm>
#include <cstddef>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/parser/simplified_token.hpp>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/sql_escapes.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {
namespace {

using TokenType = duckdb::SimplifiedTokenType;

constexpr std::string_view kUnsupportedOperands =
    "PostgreSQL JSON operators require atomic or parenthesized operands; "
    "#> currently requires a constant one-dimensional text[] path";
constexpr std::string_view kUnbalancedExpression = "unbalanced PostgreSQL JSON expression";

void Unsupported(SqlRewriteErrorOutlet failure) {
  ReportRewriteFailure(failure, std::string(kUnsupportedOperands),
                       std::string(sqlstate::kFeatureNotSupported));
}

void Reject(SqlRewriteErrorOutlet failure) {
  Unsupported(failure);
}

size_t LeftAtom(const SqlTokens& tokens, size_t end, SqlRewriteErrorOutlet failure) {
  for (;;) {
    if (end == 0) {
      Reject(failure);
      return 0;
    }
    size_t begin = end - 1;
    if (tokens.Text(begin, ")")) {
      begin = tokens.PairAt(begin);
      if (begin > 0 && tokens.AtomName(begin - 1)) {
        begin--;
      }
    } else if (!tokens.AtomName(begin) && !tokens.Word(begin, "null") &&
               !tokens.Word(begin, "json") &&
               tokens.items[begin].type != TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT &&
               tokens.items[begin].type != TokenType::SIMPLIFIED_TOKEN_NUMERIC_CONSTANT) {
      Reject(failure);
      return 0;
    }
    while (begin >= 2 && tokens.Text(begin - 1, ".") && tokens.AtomName(begin - 2)) {
      begin -= 2;
    }
    if (begin >= 2 && tokens.Text(begin - 1, "::")) {
      end = begin - 1;
      continue;
    }
    return begin;
  }
}

size_t RightAtom(const SqlTokens& tokens, size_t begin, SqlRewriteErrorOutlet failure) {
  if (begin >= tokens.items.size()) {
    Reject(failure);
    return begin;
  }
  size_t end = begin + 1;
  if (tokens.Text(begin, "(")) {
    end = tokens.PairAt(begin) + 1;
  } else if (tokens.AtomName(begin)) {
    while (tokens.Text(end, ".") && tokens.AtomName(end + 1)) {
      end += 2;
    }
    if (tokens.Text(end, "(")) {
      end = tokens.PairAt(end) + 1;
    }
  } else if (!tokens.Word(begin, "null") &&
             tokens.items[begin].type != TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT) {
    Reject(failure);
    return end;
  }
  if (tokens.Text(end, "::")) {
    end++;
    if (!tokens.AtomName(end) && !tokens.Word(end, "text") && !tokens.Word(end, "json")) {
      Reject(failure);
      return end;
    }
    end++;
    while (tokens.Text(end, ".") && tokens.AtomName(end + 1)) {
      end += 2;
    }
    if (tokens.Text(end, "[") && tokens.Text(end + 1, "]")) {
      end += 2;
    }
  }
  return end;
}

bool Boundary(const SqlTokens& tokens, size_t i) {
  if (i >= tokens.items.size()) {
    return true;
  }
  for (const char* const symbol : {"(", ")", ",", ";", "=", "<", ">", "<=", ">=", "<>", "!="}) {
    if (tokens.Text(i, symbol)) {
      return true;
    }
  }
  return std::ranges::any_of(
      std::initializer_list<const char*>{
          "select", "where", "and",  "or",      "not",    "on",     "when",     "then",
          "else",   "as",    "from", "group",   "order",  "having", "limit",    "offset",
          "end",    "is",    "in",   "between", "filter", "over",   "returning"},
      [&tokens, i](const char* word) { return tokens.Word(i, word); });
}

struct ParsedPath {
  std::string array_sql;
  std::optional<std::string> object_pointer;
};

bool CouldBeArrayIndex(const std::string& key) {
  const std::string_view span = TrimSpace(key);
  auto begin = static_cast<size_t>(span.data() - key.data());
  const size_t end = begin + span.size();
  if (begin < end && (key[begin] == '+' || key[begin] == '-')) {
    begin++;
  }
  if (begin == end) {
    return false;
  }
  return std::all_of(key.begin() + static_cast<std::ptrdiff_t>(begin),
                     key.begin() + static_cast<std::ptrdiff_t>(end),
                     [](char c) { return IsDecimalDigit(c); });
}

struct PathKey {
  std::string key;
  std::vector<bool> escaped;
  size_t end = 0;
};

PathKey ReadPathKey(std::string_view text, size_t i, bool quoted, SqlRewriteErrorOutlet failure) {
  PathKey result;
  bool closed = !quoted;
  if (quoted) {
    i++;
  }
  while (i < text.size()) {
    const char c = text[i];
    if (c == '\\') {
      if (++i >= text.size()) {
        Reject(failure);
        return result;
      }
      result.key.push_back(text[i++]);
      result.escaped.push_back(true);
    } else if (quoted && c == '"') {
      i++;
      closed = true;
      break;
    } else if (!quoted && (c == ',' || c == '}')) {
      break;
    } else {
      if (!quoted && (c == '{' || c == '"')) {
        Reject(failure);
        return result;
      }
      result.key.push_back(c);
      result.escaped.push_back(false);
      i++;
    }
  }
  if (!closed) {
    Reject(failure);
    return result;
  }
  if (!quoted) {
    while (!result.key.empty() && !result.escaped.back() && IsAsciiSpace(result.key.back())) {
      result.key.pop_back();
      result.escaped.pop_back();
    }
    if (result.key.empty()) {
      Reject(failure);
      return result;
    }
  }
  result.end = i;
  return result;
}

bool IsNullPathKey(const PathKey& path_key, bool quoted) {
  return !quoted && EqualFold(path_key.key, "NULL") &&
         std::none_of(path_key.escaped.begin(), path_key.escaped.end(), [](bool v) { return v; });
}

void AppendPathPointer(std::string& pointer, std::string_view key) {
  pointer += '/';
  for (const char c : key) {
    if (c == '~') {
      pointer += "~0";
    } else if (c == '/') {
      pointer += "~1";
    } else {
      pointer.push_back(c);
    }
  }
}

ParsedPath PathArray(std::string_view literal, SqlRewriteErrorOutlet failure) {
  ParsedPath failure_path;
  if (!IsQuotedSqlString(literal)) {
    Reject(failure);
    return failure_path;
  }
  std::string text;
  if (!DecodeSqlLiteral(literal, SqlLiteralKind::String, text)) {
    Reject(failure);
    return failure_path;
  }
  size_t i = SkipSpace(text, 0);
  if (i >= text.size() || text[i] != '{') {
    Reject(failure);
    return failure_path;
  }
  i++;
  std::vector<std::string> parts;
  std::string pointer;
  bool object_path = true;
  i = SkipSpace(text, i);
  if (i < text.size() && text[i] != '}') {
    while (true) {
      i = SkipSpace(text, i);
      const bool quoted = i < text.size() && text[i] == '"';
      const PathKey path_key = ReadPathKey(text, i, quoted, failure);
      i = path_key.end;
      const bool null_key = IsNullPathKey(path_key, quoted);
      parts.push_back(null_key ? "NULL" : duckdb::SQLString::ToString(path_key.key));
      if (null_key || path_key.key.empty() || CouldBeArrayIndex(path_key.key)) {
        object_path = false;
      }
      AppendPathPointer(pointer, path_key.key);
      if (parts.size() > 64) {
        Reject(failure);
        return failure_path;
      }
      i = SkipSpace(text, i);
      if (i >= text.size()) {
        Reject(failure);
        return failure_path;
      }
      if (text[i] == '}') {
        break;
      }
      if (text[i++] != ',') {
        Reject(failure);
        return failure_path;
      }
    }
  }
  if (i >= text.size() || text[i] != '}') {
    Reject(failure);
    return failure_path;
  }
  i = SkipSpace(text, i + 1);
  if (i != text.size()) {
    Reject(failure);
    return failure_path;
  }
  std::string result = "[";
  for (size_t p = 0; p < parts.size(); p++) {
    result += (p == 0 ? "" : ",") + parts[p];
  }
  return {result + "]::VARCHAR[]",
          object_path && !parts.empty() ? std::optional<std::string>(pointer) : std::nullopt};
}

struct Edit {
  size_t begin;
  size_t end;
  std::string text;
};

void ApplyEdits(std::string& sql, std::vector<Edit>& edits) {
  std::ranges::sort(edits,
                    [](const Edit& left, const Edit& right) { return left.begin < right.begin; });
  std::vector<Edit> selected;
  for (auto& edit : edits) {
    if (!selected.empty() && edit.begin < selected.back().end) {
      continue;
    }
    selected.push_back(std::move(edit));
  }
  for (auto& edit : std::ranges::reverse_view(selected)) {
    sql.replace(edit.begin, edit.end - edit.begin, edit.text);
  }
}

std::vector<Edit> AliasEdits(const SqlTokens& tokens) {
  std::vector<Edit> edits;
  for (size_t i = 0; i + 1 < tokens.items.size(); i++) {
    if (!tokens.Word(i, "jsonb_array_elements") || !tokens.Text(i + 1, "(") ||
        (i > 0 && tokens.Word(i - 1, "as"))) {
      continue;
    }
    const size_t close = tokens.PairAt(i + 1);
    size_t alias = close + 1;
    if (tokens.Word(alias, "with")) {
      break;
    }
    if (tokens.Word(alias, "as")) {
      alias++;
    }
    if (!tokens.AtomName(alias) || tokens.Text(alias + 1, "(")) {
      continue;
    }
    edits.push_back(Edit{tokens.items[alias].end, tokens.items[alias].end,
                         "(" + std::string(tokens.items[alias].text) + ")"});
  }
  return edits;
}

std::vector<Edit> ArrayTableEdits(const SqlTokens& tokens, const std::string& sql) {
  std::vector<Edit> edits;
  for (size_t i = 1; i + 1 < tokens.items.size(); i++) {
    if (!tokens.Word(i, "jsonb_array_elements") || !tokens.Text(i + 1, "(") ||
        !(tokens.Word(i - 1, "from") || tokens.Word(i - 1, "join") ||
          tokens.Word(i - 1, "lateral"))) {
      continue;
    }
    const size_t close = tokens.PairAt(i + 1);
    if (close == SqlTokens::kMissing) {
      break;
    }
    const bool has_alias = tokens.Word(close + 1, "as") || tokens.AtomName(close + 1);
    const auto between =
        sql.substr(tokens.items[i].end, tokens.items[i + 1].end - tokens.items[i].end);
    const auto argument =
        sql.substr(tokens.items[i + 1].end, tokens.items[close].begin - tokens.items[i + 1].end);
    std::string replacement = "unnest";
    replacement.append(between)
        .append(::hyleon::common::detail::HelperFunctionSql("__hyleon_json_array_values"))
        .append("(")
        .append(argument)
        .append("))");
    if (!has_alias) {
      replacement += " AS jsonb_array_elements(value)";
    }
    edits.push_back(Edit{tokens.items[i].begin, tokens.items[close].end, std::move(replacement)});
  }
  return edits;
}

std::vector<Edit> TypeEdits(const SqlTokens& tokens) {
  std::vector<Edit> edits;
  for (size_t i = 0; i < tokens.items.size(); i++) {
    if (!tokens.Word(i, "jsonb")) {
      continue;
    }
    size_t begin = i;
    if (i >= 2 && tokens.Text(i - 1, ".") && tokens.Word(i - 2, "pg_catalog")) {
      begin -= 2;
    }
    if (begin > 0 && tokens.Text(begin - 1, "::")) {
      edits.push_back(Edit{tokens.items[begin].begin, tokens.items[i].end, "JSON"});
      continue;
    }
    if (begin > 0 && tokens.Word(begin - 1, "as")) {
      size_t end = i + 1;
      if (tokens.Text(end, "[") && tokens.Text(end + 1, "]")) {
        end += 2;
      }
      for (size_t open = begin - 1; open > 0; open--) {
        if (tokens.Text(open, "(") && tokens.PairAt(open) == end && tokens.Word(open - 1, "cast")) {
          edits.push_back(Edit{tokens.items[begin].begin, tokens.items[i].end, "JSON"});
          break;
        }
      }
    }
  }
  return edits;
}

std::vector<Edit> OperatorEdits(const SqlTokens& tokens, const std::string& sql,
                                SqlRewriteErrorOutlet failure) {
  std::vector<Edit> edits;
  for (size_t i = 0; i < tokens.items.size(); i++) {
    if (tokens.Text(i, "#>>") || tokens.Text(i, "?|") || tokens.Text(i, "?&") ||
        (tokens.Text(i, "#") && tokens.Text(i + 1, ">>"))) {
      Reject(failure);
      return edits;
    }
    bool path = tokens.Text(i, "#>");
    size_t right = i + 1;
    if (tokens.Text(i, "#") && tokens.Text(i + 1, ">") &&
        tokens.items[i].end == tokens.items[i + 1].begin) {
      path = true;
      right++;
    }
    if (!path && !tokens.Text(i, "?")) {
      continue;
    }
    if (tokens.Text(right, ">") || tokens.Text(right, "|") || tokens.Text(right, "&")) {
      Reject(failure);
      return edits;
    }
    const size_t left = LeftAtom(tokens, i, failure);
    if (right >= tokens.items.size()) {
      Reject(failure);
      return edits;
    }
    const size_t end = RightAtom(tokens, right, failure);
    if (end <= right || end > tokens.items.size() || (left > 0 && !Boundary(tokens, left - 1)) ||
        !Boundary(tokens, end)) {
      Reject(failure);
      return edits;
    }
    std::string rhs = sql.substr(tokens.items[right].begin,
                                 tokens.items[end - 1].end - tokens.items[right].begin);
    std::optional<std::string> object_pointer;
    if (path) {
      if (tokens.Word(right, "null") && end == right + 1) {
        rhs = "NULL::VARCHAR[]";
      } else if (tokens.items[right].type == TokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT &&
                 end == right + 1) {
        auto parsed = PathArray(tokens.items[right].text, failure);
        rhs = std::move(parsed.array_sql);
        object_pointer = std::move(parsed.object_pointer);
      } else {
        Reject(failure);
        return edits;
      }
    }
    const std::string lhs =
        sql.substr(tokens.items[left].begin, tokens.items[i - 1].end - tokens.items[left].begin);
    if (object_pointer) {
      edits.push_back(Edit{
          tokens.items[left].begin, tokens.items[end - 1].end,
          "json_extract((" + lhs + "), " + duckdb::SQLString::ToString(*object_pointer) + ")"});
      continue;
    }
    std::string replacement =
        path ? ::hyleon::common::detail::HelperFunctionSql("__hyleon_jsonb_path") + "(("
             : "pg_catalog.jsonb_exists((";
    replacement.append(lhs).append("),(").append(rhs).append("))");
    edits.push_back(
        Edit{tokens.items[left].begin, tokens.items[end - 1].end, std::move(replacement)});
  }
  return edits;
}

enum class JsonPhase : unsigned char { Type, Operator, Alias, ArrayTable };

std::vector<Edit> PhaseEdits(JsonPhase phase, const SqlTokens& tokens, const std::string& sql,
                             SqlRewriteErrorOutlet failure) {
  switch (phase) {
    case JsonPhase::Type:
      return TypeEdits(tokens);
    case JsonPhase::Operator:
      return OperatorEdits(tokens, sql, failure);
    case JsonPhase::Alias:
      return AliasEdits(tokens);
    case JsonPhase::ArrayTable:
      return ArrayTableEdits(tokens, sql);
  }
  return {};
}

}

SqlText RewritePostgresJson(std::string_view sql, const SqlTokens& initial_tokens,
                            SqlRewriteErrorOutlet failure) {
  if (sql.find('#') == std::string_view::npos && sql.find('?') == std::string_view::npos &&
      !ContainsFold(sql, "jsonb")) {
    return {};
  }
  if (!initial_tokens.balanced) {
    if (sql.find('#') != std::string_view::npos || sql.find('?') != std::string_view::npos) {
      ReportRewriteFailure(failure, std::string(kUnbalancedExpression),
                           std::string(sqlstate::kSyntaxError));
    }
    return {};
  }
  std::string result(sql);
  std::optional<SqlTokens> rewritten_tokens;
  bool changed = false;
  for (size_t pass = 0; pass < 256; pass++) {
    if (pass == 0 && !IsSingleSelectSql(initial_tokens)) {
      return {};
    }
    const SqlTokens& tokens = rewritten_tokens ? *rewritten_tokens : initial_tokens;
    std::vector<Edit> edits;
    for (const JsonPhase phase :
         {JsonPhase::Type, JsonPhase::Operator, JsonPhase::Alias, JsonPhase::ArrayTable}) {
      edits = PhaseEdits(phase, tokens, result, failure);
      if (failure != nullptr && failure->has_value()) {
        return {};
      }
      if (!edits.empty()) {
        break;
      }
    }
    if (edits.empty()) {
      if (!changed) {
        return {};
      }
      auto parser = duckdb::Parser::GetBuiltinParser();
      try {
        parser.ParseQuery(result);
      } catch (const duckdb::Exception&) {
        return {};
      }
      if (parser.statements.size() != 1 ||
          parser.statements[0]->type != duckdb::StatementType::SELECT_STATEMENT) {
        return {};
      }
      auto text = std::make_unique<std::string>(std::move(result));
      SqlTokens tokens_of_result = TokenizeSql(*text, SqlBrackets::ParenthesesAndSquares);
      return {std::move(text), std::move(tokens_of_result)};
    }
    ApplyEdits(result, edits);
    rewritten_tokens = TokenizeSql(result, SqlBrackets::ParenthesesAndSquares);
    changed = true;
  }
  Reject(failure);
  return {};
}
}
