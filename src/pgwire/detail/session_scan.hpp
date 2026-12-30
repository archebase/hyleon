#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon/common/text/identifier_char.hpp"
#include "hyleon/common/text/whitespace.hpp"

namespace hyleon::pgwire {

using namespace ::hyleon::common::text;

struct ScannedQuote {
  size_t end = 0;
  bool terminated = false;
};

inline ScannedQuote ScanQuoted(std::string_view sql, size_t quote, bool doubled, bool backslash) {
  const char delimiter = sql[quote];
  size_t pos = quote + 1;
  while (pos < sql.size()) {
    if (backslash && sql[pos] == '\\' && pos + 1 < sql.size()) {
      pos += 2;
      continue;
    }
    if (sql[pos] == delimiter) {
      if (doubled && pos + 1 < sql.size() && sql[pos + 1] == delimiter) {
        pos += 2;
        continue;
      }
      return ScannedQuote{pos + 1, true};
    }
    pos++;
  }
  return ScannedQuote{sql.size(), false};
}

inline bool IsExtendedStringPrefix(std::string_view sql, size_t quote) {
  if (quote == 0 || quote >= sql.size() || sql[quote] != '\'' ||
      (sql[quote - 1] != 'E' && sql[quote - 1] != 'e')) {
    return false;
  }
  if (quote == 1) {
    return true;
  }
  return IsIdentifierByte(sql[quote - 2]);
}

inline size_t SkipQuotedLiteral(std::string_view sql, size_t quote) {
  const bool extended = sql[quote] == '\'' && IsExtendedStringPrefix(sql, quote);
  return ScanQuoted(sql, quote, true, extended).end;
}

inline size_t SkipDollarQuoted(std::string_view sql, size_t dollar) {
  size_t tag_end = dollar + 1;
  while (tag_end < sql.size() && (IsIdentifierChar(sql[tag_end]) || sql[tag_end] == '_') &&
         sql[tag_end] != '$') {
    tag_end++;
  }
  if (tag_end >= sql.size() || sql[tag_end] != '$') {
    return dollar + 1;
  }
  const std::string_view tag = sql.substr(dollar, tag_end - dollar + 1);
  const size_t close = sql.find(tag, tag_end + 1);
  return close == std::string_view::npos ? sql.size() : close + tag.size();
}

inline size_t SkipLineComment(std::string_view sql, size_t dashes) {
  const size_t end = sql.find('\n', dashes);
  return end == std::string_view::npos ? sql.size() : end + 1;
}

inline size_t SkipBlockComment(std::string_view sql, size_t open) {
  size_t depth = 0;
  size_t pos = open;
  while (pos + 1 < sql.size()) {
    if (sql[pos] == '/' && sql[pos + 1] == '*') {
      depth++;
      pos += 2;
      continue;
    }
    if (sql[pos] == '*' && sql[pos + 1] == '/') {
      depth--;
      pos += 2;
      if (depth == 0) {
        return pos;
      }
      continue;
    }
    pos++;
  }
  return sql.size();
}

inline size_t SkipComment(std::string_view sql, size_t pos) {
  if (pos + 1 >= sql.size()) {
    return pos;
  }
  if (sql[pos] == '-' && sql[pos + 1] == '-') {
    return SkipLineComment(sql, pos);
  }
  if (sql[pos] == '/' && sql[pos + 1] == '*') {
    return SkipBlockComment(sql, pos);
  }
  return pos;
}

inline size_t SkipSqlAtom(std::string_view sql, size_t pos) {
  const char c = sql[pos];
  if (c == '\'' || c == '"') {
    return SkipQuotedLiteral(sql, pos);
  }
  if (c == '$') {
    return SkipDollarQuoted(sql, pos);
  }
  return SkipComment(sql, pos);
}

inline size_t SkipTrivia(std::string_view sql, size_t pos) {
  while (pos < sql.size()) {
    const size_t skipped_comments = SkipComment(sql, pos);
    if (skipped_comments != pos) {
      pos = skipped_comments;
      continue;
    }
    const size_t skipped_spaces = SkipSpace(sql, pos);
    if (skipped_spaces == pos) {
      break;
    }
    pos = skipped_spaces;
  }
  return pos;
}

inline std::string_view NextWord(std::string_view sql, size_t& pos) {
  pos = SkipTrivia(sql, pos);
  const size_t start = pos;
  while (pos < sql.size() && IsIdentifierChar(sql[pos])) {
    pos++;
  }
  return sql.substr(start, pos - start);
}

enum class SqlLexemeKind : unsigned char {
  End,
  Word,
  QuotedIdentifier,
  String,
  DollarQuoted,
  Symbol,
};

struct SqlLexeme {
  SqlLexemeKind kind = SqlLexemeKind::End;
  std::string_view text;
  size_t end = 0;

  [[nodiscard]] bool IsSymbol(char symbol) const {
    return kind == SqlLexemeKind::Symbol && text.size() == 1 && text[0] == symbol;
  }
};

inline SqlLexeme NextLexeme(std::string_view sql, size_t& pos) {
  pos = SkipTrivia(sql, pos);
  if (pos >= sql.size()) {
    return SqlLexeme{SqlLexemeKind::End, {}, sql.size()};
  }
  const size_t start = pos;
  const char first = sql[pos];
  if (first == '\'' || first == '"') {
    const bool literal = first == '\'';
    pos = literal ? SkipQuotedLiteral(sql, pos) : ScanQuoted(sql, pos, true, false).end;
    return SqlLexeme{literal ? SqlLexemeKind::String : SqlLexemeKind::QuotedIdentifier,
                     sql.substr(start, pos - start), pos};
  }
  if (first == '$') {
    const size_t dollar_quoted = SkipDollarQuoted(sql, pos);
    if (dollar_quoted > pos + 1) {
      pos = dollar_quoted;
      return SqlLexeme{SqlLexemeKind::DollarQuoted, sql.substr(start, pos - start), pos};
    }
  }
  if (IsIdentifierChar(first)) {
    while (pos < sql.size() && IsIdentifierChar(sql[pos])) {
      pos++;
    }
    return SqlLexeme{SqlLexemeKind::Word, sql.substr(start, pos - start), pos};
  }
  pos++;
  return SqlLexeme{SqlLexemeKind::Symbol, sql.substr(start, 1), pos};
}

inline std::vector<std::string_view> SplitTopLevel(std::string_view sql, char separator,
                                                   bool track_parentheses = false) {
  std::vector<std::string_view> pieces;
  size_t start = 0;
  size_t pos = 0;
  size_t depth = 0;
  while (pos < sql.size()) {
    const char c = sql[pos];
    const size_t skipped = SkipSqlAtom(sql, pos);
    if (skipped != pos) {
      pos = skipped;
      continue;
    }
    if (track_parentheses && c == '(') {
      depth++;
      pos++;
      continue;
    }
    if (track_parentheses && c == ')') {
      depth = depth > 0 ? depth - 1 : 0;
      pos++;
      continue;
    }
    if (c == separator && depth == 0) {
      pieces.push_back(sql.substr(start, pos - start));
      start = pos + 1;
    }
    pos++;
  }
  pieces.push_back(sql.substr(start));
  return pieces;
}

inline size_t FindMatchingParen(std::string_view sql, size_t open) {
  size_t depth = 0;
  size_t pos = open;
  while (pos < sql.size()) {
    const char c = sql[pos];
    const size_t skipped = SkipSqlAtom(sql, pos);
    if (skipped != pos) {
      pos = skipped;
      continue;
    }
    if (c == '(') {
      depth++;
      pos++;
      continue;
    }
    if (c == ')') {
      depth--;
      if (depth == 0) {
        return pos;
      }
      pos++;
      continue;
    }
    pos++;
  }
  return std::string_view::npos;
}

}
