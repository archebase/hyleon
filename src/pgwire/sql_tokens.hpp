#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/parser/parser.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/whitespace.hpp"

namespace hyleon::pgwire {

enum class SqlBrackets : unsigned char { kParentheses, kParenthesesAndSquares };

struct SqlRewriteFailure {
  std::string message;
  std::string sqlstate;
};

using SqlRewriteError = std::optional<SqlRewriteFailure>;
using SqlRewriteErrorOutlet = SqlRewriteError*;

class SqlRewriteRejection final : public std::runtime_error {
public:
  SqlRewriteRejection(const SqlRewriteFailure& failure)
      : std::runtime_error(failure.message), sqlstate_(failure.sqlstate) {}

  [[nodiscard]] const std::string& sqlstate() const {
    return sqlstate_;
  }

private:
  std::string sqlstate_;
};

class SqlRewriteErrorSignal final : public std::runtime_error {
public:
  explicit SqlRewriteErrorSignal(const SqlRewriteFailure& failure)
      : std::runtime_error(failure.message), failure_(failure) {}

  [[nodiscard]] SqlRewriteRejection rejection() const {
    return {failure_};
  }

private:
  SqlRewriteFailure failure_;
};

inline void ReportRewriteFailure(SqlRewriteErrorOutlet outlet, std::string message,
                                 std::string sqlstate) {
  const SqlRewriteFailure failure{.message = std::move(message), .sqlstate = std::move(sqlstate)};
  if (outlet != nullptr) {
    if (!outlet->has_value()) {
      *outlet = failure;
    }
    return;
  }
  throw SqlRewriteErrorSignal(failure);
}

struct SqlToken {
  std::string_view text;
  duckdb::SimplifiedTokenType type;
  size_t begin;
  size_t end;
  std::string folded;
};

struct SqlRange {
  size_t begin;
  size_t end;
};

struct SqlTokens {
  static constexpr size_t kMissing = static_cast<size_t>(-1);

  std::vector<SqlToken> items;
  std::vector<SqlToken> comments;
  std::vector<size_t> pair;
  bool balanced = true;

  [[nodiscard]] bool Text(size_t position, std::string_view value) const {
    return position < items.size() && items[position].text == value;
  }

  bool Word(size_t position, const char* value) const {
    if (position >= items.size()) {
      return false;
    }
    const auto& token = items[position];
    return (token.type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
            token.type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_KEYWORD) &&
           EqualFold(token.folded, value);
  }

  [[nodiscard]] bool Name(size_t position) const {
    return position < items.size() &&
           (items[position].type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
            items[position].type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_KEYWORD);
  }

  [[nodiscard]] bool AtomName(size_t position) const {
    return position < items.size() &&
           (items[position].type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
            Word(position, "cast") || Word(position, "coalesce") || Word(position, "nullif"));
  }

  [[nodiscard]] size_t PairAt(size_t position) const {
    return position < pair.size() ? pair[position] : kMissing;
  }

  [[nodiscard]] size_t CloseOf(size_t open) const {
    if (!Text(open, "(")) {
      return kMissing;
    }
    const size_t close = PairAt(open);
    return Text(close, ")") ? close : kMissing;
  }
};

inline std::vector<SqlToken> LexSql(std::string_view sql) {
  const auto raw = duckdb::Parser::Tokenize(std::string(sql));
  std::vector<SqlToken> tokens;
  tokens.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); i++) {
    const size_t raw_end = i + 1 < raw.size() ? raw[i + 1].start : sql.size();
    const size_t end = TrimmedEnd(sql, raw_end);
    const std::string_view text = sql.substr(raw[i].start, end - raw[i].start);
    tokens.push_back(SqlToken{text, raw[i].type, raw[i].start, end, FoldAscii(text)});
  }
  return tokens;
}

inline SqlTokens TokenizeSql(std::string_view sql,
                             SqlBrackets brackets = SqlBrackets::kParentheses) {
  SqlTokens result;
  for (const auto& token : LexSql(sql)) {
    if (token.type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_COMMENT) {
      result.comments.push_back(token);
    } else {
      result.items.push_back(token);
    }
  }
  result.pair.assign(result.items.size(), SqlTokens::kMissing);
  std::vector<size_t> stack;
  for (size_t i = 0; i < result.items.size(); i++) {
    const auto text = result.items[i].text;
    const bool square = brackets == SqlBrackets::kParenthesesAndSquares;
    if (text == "(" || (square && text == "[")) {
      stack.push_back(i);
      continue;
    }
    if (text != ")" && !(square && text == "]")) {
      continue;
    }
    const std::string_view opener = text == ")" ? "(" : "[";
    if (stack.empty() || result.items[stack.back()].text != opener) {
      result.balanced = false;
      continue;
    }
    const size_t open = stack.back();
    stack.pop_back();
    result.pair[open] = i;
    result.pair[i] = open;
  }
  if (!stack.empty()) {
    result.balanced = false;
  }
  return result;
}

class SqlText {
public:
  SqlText() = default;

  explicit SqlText(std::string sql, SqlBrackets brackets = SqlBrackets::kParentheses)
      : sql_(std::make_unique<std::string>(std::move(sql))),
        tokens_(TokenizeSql(*sql_, brackets)) {}

  SqlText(std::unique_ptr<std::string> sql, SqlTokens tokens)
      : sql_(std::move(sql)), tokens_(std::move(tokens)) {}

  SqlText(const SqlText&) = delete;
  SqlText& operator=(const SqlText&) = delete;
  SqlText(SqlText&&) noexcept = default;
  SqlText& operator=(SqlText&&) noexcept = default;
  ~SqlText() = default;

  [[nodiscard]] bool empty() const {
    return sql_ == nullptr || sql_->empty();
  }

  [[nodiscard]] std::string_view sql() const {
    return sql_ == nullptr ? std::string_view{} : std::string_view(*sql_);
  }

  [[nodiscard]] const SqlTokens& tokens() const {
    return tokens_;
  }

private:
  // The token views point into this string. It must outlive them and be stored
  // before tokenizing: moving a std::string with the small-string optimization
  // would leave views into the old buffer.
  std::unique_ptr<std::string> sql_;
  SqlTokens tokens_;
};

inline SqlRange Unwrap(const SqlTokens& tokens, SqlRange range) {
  while (range.begin < range.end && tokens.Text(range.begin, "(") &&
         tokens.PairAt(range.begin) == range.end - 1) {
    range.begin++;
    range.end--;
  }
  return range;
}

inline bool DropsComment(const SqlTokens& tokens, const SqlToken& comment, SqlRange edit,
                         const std::vector<SqlRange>& kept) {
  if (comment.begin < edit.begin || comment.end > edit.end) {
    return false;
  }
  const bool retained = std::ranges::any_of(kept, [&](const SqlRange& range) {
    return comment.begin >= tokens.items[range.begin].begin &&
           comment.end <= tokens.items[range.end - 1].end;
  });
  return !retained;
}

inline std::string ReplacePreservingComments(const SqlTokens& tokens, SqlRange edit,
                                             const std::vector<SqlRange>& kept,
                                             std::string_view text) {
  const SqlToken* dropped = nullptr;
  size_t dropped_count = 0;
  for (const auto& comment : tokens.comments) {
    if (!DropsComment(tokens, comment, edit, kept)) {
      continue;
    }
    if (dropped == nullptr) {
      dropped = &comment;
    }
    dropped_count++;
  }
  if (dropped_count == 0) {
    return std::string(text);
  }
  std::string result;
  result.reserve(text.size() + 4);
  result += '(';
  if (dropped_count == 1) {
    result.append(dropped->text).append("\n");
  } else {
    for (const auto& comment : tokens.comments) {
      if (DropsComment(tokens, comment, edit, kept)) {
        result.append(comment.text).append("\n");
      }
    }
  }
  result += text;
  result += ')';
  return result;
}

inline bool IsSingleSelectSql(const SqlTokens& tokens, size_t begin = 0) {
  if (begin >= tokens.items.size() ||
      (!tokens.Word(begin, "select") && !tokens.Word(begin, "with"))) {
    return false;
  }
  for (size_t i = begin; i + 1 < tokens.items.size(); i++) {
    if (tokens.Text(i, ";")) {
      return false;
    }
  }
  return true;
}

}
