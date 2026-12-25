#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/copy.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/identifier_char.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/whitespace.hpp"
#include "session_internal.hpp"
#include "sql_escapes.hpp"

namespace hyleon::pgwire {

namespace {

class Cursor {
public:
  explicit Cursor(std::string_view sql) : sql_(sql) {}

  void SkipTrivia() {
    pos_ = hyleon::pgwire::SkipTrivia(sql_, pos_);
  }

  [[nodiscard]] size_t Position() const {
    return pos_;
  }

  bool AtEnd() {
    SkipTrivia();
    return pos_ >= sql_.size();
  }

  char Peek() {
    SkipTrivia();
    return pos_ < sql_.size() ? sql_[pos_] : '\0';
  }

  bool AtStringLiteral() {
    SkipTrivia();
    if (pos_ >= sql_.size()) {
      return false;
    }
    if (sql_[pos_] == '\'') {
      return true;
    }
    return IsExtendedStringPrefix(sql_, pos_ + 1);
  }

  bool Accept(char expected) {
    SkipTrivia();
    if (pos_ < sql_.size() && sql_[pos_] == expected) {
      pos_++;
      return true;
    }
    return false;
  }

  bool AcceptKeyword(std::string_view keyword) {
    SkipTrivia();
    if (!MatchesWord(keyword)) {
      return false;
    }
    pos_ += keyword.size();
    return true;
  }

  std::string PeekWord() {
    SkipTrivia();
    if (pos_ >= sql_.size() || !IsIdentifierStart(sql_[pos_])) {
      return {};
    }
    size_t end = pos_;
    while (end < sql_.size() && IsIdentifierChar(sql_[end])) {
      end++;
    }
    return std::string(sql_.substr(pos_, end - pos_));
  }

  std::string PeekBareValue() {
    SkipTrivia();
    if (pos_ >= sql_.size() || (!IsIdentifierStart(sql_[pos_]) && !IsDecimalDigit(sql_[pos_]))) {
      return {};
    }
    size_t end = pos_;
    while (end < sql_.size() && (IsIdentifierChar(sql_[end]) || sql_[end] == '.')) {
      end++;
    }
    return std::string(sql_.substr(pos_, end - pos_));
  }

  bool ReadName(std::string& out, CopyError& error) {
    SkipTrivia();
    if (pos_ >= sql_.size()) {
      return RejectCopy(error, sqlstate::SYNTAX_ERROR, "unexpected end of the COPY statement");
    }
    if (sql_[pos_] == '"') {
      const size_t start = pos_;
      pos_++;
      for (;;) {
        if (pos_ >= sql_.size()) {
          return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                            "unterminated quoted identifier in the COPY statement");
        }
        if (sql_[pos_] == '"') {
          if (pos_ + 1 < sql_.size() && sql_[pos_ + 1] == '"') {
            pos_ += 2;
            continue;
          }
          pos_++;
          break;
        }
        pos_++;
      }
      out.assign(sql_.substr(start, pos_ - start));
      return true;
    }
    if (!IsIdentifierStart(sql_[pos_])) {
      return RejectCopy(error, sqlstate::SYNTAX_ERROR, "expected a name in the COPY statement");
    }
    const size_t start = pos_;
    while (pos_ < sql_.size() && IsIdentifierChar(sql_[pos_])) {
      pos_++;
    }
    out.assign(sql_.substr(start, pos_ - start));
    return true;
  }

  bool ReadQualifiedName(std::string& out, CopyError& error) {
    if (!ReadName(out, error)) {
      return false;
    }
    for (;;) {
      SkipTrivia();
      if (pos_ >= sql_.size() || sql_[pos_] != '.') {
        return true;
      }
      pos_++;
      std::string part;
      if (!ReadName(part, error)) {
        return false;
      }
      out += ".";
      out += part;
    }
  }

  bool ReadParenthesizedQuery(std::string& out, CopyError& error) {
    SkipTrivia();
    if (pos_ >= sql_.size() || sql_[pos_] != '(') {
      return RejectCopy(error, sqlstate::SYNTAX_ERROR, "expected a query in parentheses");
    }
    const size_t close = FindMatchingParen(sql_, pos_);
    if (close == std::string_view::npos) {
      return RejectCopy(error, sqlstate::SYNTAX_ERROR, "unterminated query in the COPY statement");
    }
    out.assign(sql_.substr(pos_, close + 1 - pos_));
    pos_ = close + 1;
    return true;
  }

  bool ReadStringLiteral(std::string& out, CopyError& error) {
    SkipTrivia();
    const bool extended = IsExtendedStringPrefix(sql_, pos_ + 1);
    if (extended) {
      pos_++;
    }
    if (pos_ >= sql_.size() || sql_[pos_] != '\'') {
      return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                        "expected a string literal in the COPY options");
    }
    pos_++;
    out.clear();
    for (;;) {
      if (pos_ >= sql_.size()) {
        return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                          "unterminated string literal in the COPY options");
      }
      const char c = sql_[pos_];
      if (c == '\'') {
        if (pos_ + 1 < sql_.size() && sql_[pos_ + 1] == '\'') {
          out.push_back('\'');
          pos_ += 2;
          continue;
        }
        pos_++;
        return true;
      }
      if (extended && c == '\\' && pos_ + 1 < sql_.size()) {
        const char escaped = sql_[pos_ + 1];
        pos_ += 2;
        if (!DecodeBackslashEscape(sql_, pos_, escaped, BackslashEscapeSyntax::kSqlString, out)) {
          return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                            "invalid escape sequence in the COPY options");
        }
        continue;
      }
      out.push_back(c);
      pos_++;
    }
  }

private:
  [[nodiscard]] bool MatchesWord(std::string_view word) const {
    if (pos_ + word.size() > sql_.size()) {
      return false;
    }
    if (!EqualFold(sql_.substr(pos_, word.size()), word)) {
      return false;
    }
    const size_t end = pos_ + word.size();
    return end >= sql_.size() || !IsIdentifierChar(sql_[end]);
  }

  std::string_view sql_;
  size_t pos_ = 0;
};

std::string CanonicalName(std::string_view name) {
  return duckdb::StringUtil::Replace(FoldAscii(name), "-", "_");
}

bool IsBareOption(const std::string& name) {
  return name == "csv" || name == "binary" || name == "oids" || name == "freeze" ||
         name == "header";
}

bool ReadParenthesizedOptions(Cursor& cursor, std::vector<ParsedOption>& options,
                              CopyError& error) {
  if (cursor.Accept(')')) {
    return true;
  }
  for (;;) {
    ParsedOption option;
    if (!cursor.ReadName(option.name, error)) {
      return false;
    }
    option.name = CanonicalName(option.name);
    if (cursor.AtStringLiteral()) {
      if (!cursor.ReadStringLiteral(option.value, error)) {
        return false;
      }
      option.has_value = true;
    } else {
      const std::string word = cursor.PeekBareValue();
      if (!word.empty()) {
        cursor.AcceptKeyword(word);
        option.value = word;
        option.has_value = true;
      }
    }
    options.push_back(std::move(option));
    if (cursor.Accept(',')) {
      continue;
    }
    if (cursor.Accept(')')) {
      return true;
    }
    return RejectCopy(error, sqlstate::SYNTAX_ERROR, "expected \",\" or \")\" in the COPY options");
  }
}

bool ReadLegacyOptions(Cursor& cursor, std::vector<ParsedOption>& options, CopyError& error) {
  while (!cursor.AtEnd()) {
    ParsedOption option;
    if (!cursor.ReadName(option.name, error)) {
      return false;
    }
    option.name = CanonicalName(option.name);
    if (!IsBareOption(option.name)) {
      if (cursor.AtStringLiteral()) {
        if (!cursor.ReadStringLiteral(option.value, error)) {
          return false;
        }
        option.has_value = true;
      } else {
        const std::string word = cursor.PeekWord();
        if (word.empty()) {
          return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                            "option \"" + option.name + "\" requires a value");
        }
        cursor.AcceptKeyword(word);
        option.value = word;
        option.has_value = true;
      }
    }
    options.push_back(std::move(option));
  }
  return true;
}

struct OptionState {
  bool saw_delimiter = false;
  bool saw_null = false;
  bool saw_quote = false;
};

bool ApplyFormatOption(const ParsedOption& option, CopyOptions& parsed, CopyError& error) {
  if (option.name == "format" && !option.has_value) {
    return RejectCopy(error, sqlstate::SYNTAX_ERROR, "COPY format requires a value");
  }
  const std::string format = option.name == "format" ? option.value : option.name;
  if (EqualFold(format, "csv")) {
    parsed.format = CopyOptions::Format::Csv;
    return true;
  }
  if (EqualFold(format, "text")) {
    parsed.format = CopyOptions::Format::Text;
    return true;
  }
  if (EqualFold(format, "binary")) {
    parsed.format = CopyOptions::Format::Binary;
    return true;
  }
  return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                    "COPY format \"" + format + "\" not recognized");
}

bool ApplyHeaderOption(const ParsedOption& option, CopyOptions& parsed, CopyError& error) {
  if (!option.has_value) {
    parsed.header = true;
    return true;
  }
  const std::optional<bool> header = ParseBoolTextOption(option.value);
  if (!header.has_value()) {
    return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                      "COPY header requires a Boolean value");
  }
  parsed.header = *header;
  return true;
}

bool ApplyDelimiterOption(const ParsedOption& option, CopyOptions& parsed, OptionState& state,
                          CopyError& error) {
  if (!option.has_value) {
    return RejectCopy(error, sqlstate::SYNTAX_ERROR, "COPY delimiter requires a value");
  }
  if (option.value.size() != 1) {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY delimiter must be a single one-byte character");
  }
  parsed.delimiter = option.value[0];
  state.saw_delimiter = true;
  return true;
}

bool ApplyQuoteOrEscapeOption(const ParsedOption& option, CopyOptions& parsed, OptionState& state,
                              CopyError& error) {
  if (!option.has_value) {
    return RejectCopy(error, sqlstate::SYNTAX_ERROR, "COPY " + option.name + " requires a value");
  }
  if (option.value.size() != 1) {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY " + option.name + " must be a single one-byte character");
  }
  if (option.name == "quote") {
    parsed.quote = option.value[0];
    state.saw_quote = true;
  } else {
    parsed.escape = option.value[0];
    parsed.has_escape = true;
  }
  return true;
}

bool ApplyNullOption(const ParsedOption& option, CopyOptions& parsed, OptionState& state,
                     CopyError& error) {
  if (!option.has_value) {
    return RejectCopy(error, sqlstate::SYNTAX_ERROR, "COPY null requires a value");
  }
  parsed.null_string = option.value;
  state.saw_null = true;
  return true;
}

bool ApplyEncodingOption(const ParsedOption& option, CopyError& error) {
  if (!option.has_value) {
    return RejectCopy(error, sqlstate::SYNTAX_ERROR, "COPY encoding requires a value");
  }
  if (!EqualFold(option.value, "utf8") && !EqualFold(option.value, "utf-8")) {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY FROM STDIN with ENCODING " + option.value +
                          " is not supported by this server, only UTF8");
  }
  return true;
}

bool RejectUnsupportedOption(const ParsedOption& option, CopyError& error) {
  const std::string& name = option.name;
  if (name == "force_null" || name == "force_not_null") {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY FROM STDIN with FORCE_NULL or FORCE_NOT_NULL is not supported by this "
                      "server");
  }
  if (name == "freeze" || name == "oids") {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY FROM STDIN with " + name + " is not supported by this server");
  }
  return RejectCopy(error, sqlstate::SYNTAX_ERROR, "option \"" + name + "\" not recognized");
}

bool ApplyOption(const ParsedOption& option, CopyOptions& parsed, OptionState& state,
                 CopyError& error) {
  const std::string& name = option.name;
  if (name == "format" || name == "csv" || name == "binary") {
    return ApplyFormatOption(option, parsed, error);
  }
  if (name == "header") {
    return ApplyHeaderOption(option, parsed, error);
  }
  if (name == "delimiter") {
    return ApplyDelimiterOption(option, parsed, state, error);
  }
  if (name == "quote" || name == "escape") {
    return ApplyQuoteOrEscapeOption(option, parsed, state, error);
  }
  if (name == "null") {
    return ApplyNullOption(option, parsed, state, error);
  }
  if (name == "encoding") {
    return ApplyEncodingOption(option, error);
  }
  return RejectUnsupportedOption(option, error);
}

bool ValidateBinaryOptions(const std::vector<ParsedOption>& options, CopyError& error) {
  for (const ParsedOption& option : options) {
    if (option.name == "delimiter" || option.name == "null") {
      return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                        "cannot specify " + UnfoldAscii(option.name) + " in BINARY mode");
    }
    if (option.name == "header") {
      return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                        "cannot specify HEADER in BINARY mode");
    }
    if (option.name == "quote" || option.name == "escape") {
      return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                        "COPY " + option.name + " available only in CSV mode");
    }
  }
  return true;
}

bool ValidateTextOptions(CopyOptions& parsed, const OptionState& state, CopyError& error) {
  const bool csv = parsed.format == CopyOptions::Format::Csv;
  if (!csv && parsed.has_escape) {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY escape available only in CSV mode");
  }
  if (!csv && state.saw_quote) {
    return RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
                      "COPY quote available only in CSV mode");
  }
  if (!state.saw_delimiter) {
    parsed.delimiter = csv ? ',' : '\t';
  }
  if (parsed.delimiter == '\n' || parsed.delimiter == '\r') {
    return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                      "COPY delimiter cannot be newline or carriage return");
  }
  if (!state.saw_null) {
    parsed.null_string = csv ? "" : "\\N";
  }
  if (csv) {
    if (!state.saw_quote) {
      parsed.quote = '"';
    }
    if (!parsed.has_escape) {
      parsed.escape = parsed.quote;
      parsed.has_escape = true;
    }
    if (parsed.delimiter == parsed.quote) {
      return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                        "COPY delimiter and quote must be different");
    }
    if (parsed.quote == '\n' || parsed.quote == '\r') {
      return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                        "COPY quote must not be a newline or carriage return");
    }
    if (parsed.escape == '\n' || parsed.escape == '\r') {
      return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                        "COPY escape must not be a newline or carriage return");
    }
  }
  if (parsed.null_string.find(parsed.delimiter) != std::string::npos) {
    return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                      "COPY delimiter must not appear in the NULL specification");
  }
  if (csv && parsed.null_string.find(parsed.quote) != std::string::npos) {
    return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                      "CSV quote character must not appear in the NULL specification");
  }
  if (parsed.null_string.find('\r') != std::string::npos ||
      parsed.null_string.find('\n') != std::string::npos) {
    return RejectCopy(error, sqlstate::INVALID_PARAMETER_VALUE,
                      "COPY NULL string must not contain newline or carriage return");
  }
  return true;
}

bool ApplyOptions(const std::vector<ParsedOption>& options, CopyOptions& parsed, CopyError& error) {
  OptionState state;
  for (const ParsedOption& option : options) {
    if (!ApplyOption(option, parsed, state, error)) {
      return false;
    }
  }
  if (parsed.format == CopyOptions::Format::Binary) {
    return ValidateBinaryOptions(options, error);
  }
  return ValidateTextOptions(parsed, state, error);
}

bool NamesBinaryFormat(const std::vector<ParsedOption>& options) {
  bool named = false;
  for (const ParsedOption& option : options) {
    if (option.name == "binary") {
      named = true;
      continue;
    }
    if (option.name != "format") {
      if (option.name == "csv" || option.name == "text") {
        return false;
      }
      continue;
    }
    named = EqualFold(option.value, "binary");
    if (!named) {
      return false;
    }
  }
  return named;
}

bool IsCsvFormat(const std::string& format) {
  return EqualFold(format, "csv");
}

bool HasCsvName(const std::string& path) {
  const std::string name = FoldAscii(path);
  return duckdb::StringUtil::EndsWith(name, ".csv") ||
         duckdb::StringUtil::EndsWith(name, ".csv.gz") ||
         duckdb::StringUtil::EndsWith(name, ".csv.zst");
}

bool ReadCopySource(Cursor& cursor, CopyRequest& parsed, CopyError& error) {
  if (cursor.Peek() == '(') {
    parsed.source_is_query = true;
    if (cursor.ReadParenthesizedQuery(parsed.source, error)) {
      return true;
    }
  } else if (cursor.ReadQualifiedName(parsed.source, error)) {
    return true;
  }
  return false;
}

bool ReadCopyColumns(Cursor& cursor, CopyRequest& parsed, CopyError& error) {
  if (parsed.source_is_query || !cursor.Accept('(')) {
    return true;
  }
  for (;;) {
    std::string column;
    if (!cursor.ReadName(column, error)) {
      return false;
    }
    parsed.columns.push_back(std::move(column));
    if (cursor.Accept(',')) {
      continue;
    }
    if (cursor.Accept(')')) {
      return true;
    }
    return RejectCopy(error, sqlstate::SYNTAX_ERROR,
                      "expected \",\" or \")\" in the COPY column list");
  }
}

CopyParseOutcome ReadCopyDirection(Cursor& cursor, CopyRequest& parsed, CopyError& error) {
  if (cursor.AcceptKeyword("TO")) {
    parsed.direction =
        cursor.AcceptKeyword("STDOUT") ? CopyDirection::ToStdout : CopyDirection::ToFile;
  } else if (cursor.AcceptKeyword("FROM")) {
    if (cursor.AcceptKeyword("STDIN")) {
      parsed.direction = CopyDirection::FromStdin;
    } else if (parsed.source_is_query) {
      RejectCopy(error, sqlstate::SYNTAX_ERROR, "COPY FROM not supported with query");
      return CopyParseOutcome::Rejected;
    } else {
      parsed.direction = CopyDirection::FromFile;
    }
  } else {
    return CopyParseOutcome::NotCopy;
  }
  return CopyParseOutcome::Accepted;
}

CopyParseOutcome ReadCopyPath(Cursor& cursor, CopyRequest& parsed, CopyError& error) {
  if (parsed.direction != CopyDirection::ToFile && parsed.direction != CopyDirection::FromFile) {
    return CopyParseOutcome::Accepted;
  }
  if (cursor.AcceptKeyword("PROGRAM")) {
    RejectCopy(error, sqlstate::FEATURE_NOT_SUPPORTED,
               "COPY " + std::string(parsed.direction == CopyDirection::ToFile ? "TO" : "FROM") +
                   " PROGRAM is not supported by this server");
    return CopyParseOutcome::Rejected;
  }
  return cursor.ReadStringLiteral(parsed.path, error) ? CopyParseOutcome::Accepted
                                                      : CopyParseOutcome::NotCopy;
}

}

CopyParseOutcome ParseCopySyntax(std::string_view sql, CopySyntax& syntax, CopyError& error) {
  syntax = CopySyntax();
  Cursor cursor(sql);
  if (!cursor.AcceptKeyword("COPY")) {
    return CopyParseOutcome::NotCopy;
  }
  CopyRequest& parsed = syntax.statement;
  if (!ReadCopySource(cursor, parsed, error) || !ReadCopyColumns(cursor, parsed, error)) {
    return CopyParseOutcome::Rejected;
  }
  if (const auto direction = ReadCopyDirection(cursor, parsed, error);
      direction != CopyParseOutcome::Accepted) {
    return direction;
  }
  if (const auto path = ReadCopyPath(cursor, parsed, error); path != CopyParseOutcome::Accepted) {
    return path;
  }

  cursor.AcceptKeyword("WITH");
  syntax.options_at = cursor.Position();
  const char next = cursor.AtEnd() ? '\0' : cursor.Peek();
  if (next == '(') {
    syntax.parenthesized = true;
    cursor.Accept('(');
    if (!ReadParenthesizedOptions(cursor, syntax.options, error)) {
      return CopyParseOutcome::Rejected;
    }
    syntax.options_end = cursor.Position() - 1;
  } else if (next != '\0' && next != ';') {
    if (!ReadLegacyOptions(cursor, syntax.options, error)) {
      return CopyParseOutcome::Rejected;
    }
  }
  for (const ParsedOption& option : syntax.options) {
    if (option.name == "header") {
      syntax.header_explicit = true;
      break;
    }
  }
  syntax.trailing_text = !cursor.AtEnd();
  syntax.accepted = true;
  return CopyParseOutcome::Accepted;
}

namespace {

std::string OptionGroup(const std::string& name) {
  if (name == "format" || name == "csv" || name == "binary") {
    return "format";
  }
  return name;
}

CopyParseOutcome ApplyCopySyntax(CopySyntax& syntax, CopyError& error) {
  const CopyRequest& parsed = syntax.statement;
  const bool file =
      parsed.direction == CopyDirection::ToFile || parsed.direction == CopyDirection::FromFile;
  if (file && !NamesBinaryFormat(syntax.options)) {
    return CopyParseOutcome::NotCopy;
  }
  std::vector<std::string> seen_groups;
  seen_groups.reserve(syntax.options.size());
  for (const ParsedOption& option : syntax.options) {
    const std::string group = OptionGroup(option.name);
    if (std::find(seen_groups.begin(), seen_groups.end(), group) != seen_groups.end()) {
      RejectCopy(error, sqlstate::SYNTAX_ERROR, "conflicting or redundant options");
      return CopyParseOutcome::Rejected;
    }
    seen_groups.push_back(group);
  }
  if (!ApplyOptions(syntax.options, syntax.statement.options, error)) {
    return CopyParseOutcome::Rejected;
  }
  if (syntax.trailing_text) {
    return CopyParseOutcome::NotCopy;
  }
  return CopyParseOutcome::Accepted;
}

}

CopyParseOutcome ParseCopyStatement(std::string_view sql, CopyRequest& statement,
                                    CopyError& error) {
  CopySyntax syntax;
  const CopyParseOutcome outcome = ParseCopyStatement(sql, syntax, error);
  if (outcome != CopyParseOutcome::Accepted) {
    return outcome;
  }
  statement = std::move(syntax.statement);
  return outcome;
}

CopyParseOutcome ParseCopyStatement(std::string_view sql, CopySyntax& syntax, CopyError& error) {
  const CopyParseOutcome outcome = ParseCopySyntax(sql, syntax, error);
  if (outcome != CopyParseOutcome::Accepted) {
    return outcome;
  }
  return ApplyCopySyntax(syntax, error);
}

bool ResolvedCopyFormatIsCsv(const CopySyntax& syntax) {
  std::string format;
  for (const ParsedOption& option : syntax.options) {
    if (option.name == "format") {
      format = option.value;
      continue;
    }
    if (!syntax.parenthesized && (option.name == "csv" || option.name == "text")) {
      format = option.name;
    }
  }
  return format.empty() ? HasCsvName(syntax.statement.path) : IsCsvFormat(format);
}

bool RebuildableCopyOption(const ParsedOption& option, CopyDirection direction) {
  const bool formats = option.name == "format" || option.name == "csv" || option.name == "text";
  const bool same_name =
      option.name == "delimiter" || option.name == "quote" || option.name == "escape";
  if (!formats && !same_name && option.name != "null" && option.name != "encoding") {
    return false;
  }
  return option.name != "encoding" || direction == CopyDirection::FromFile;
}

std::string RebuiltCopyOption(const ParsedOption& option) {
  if (option.name == "format" || option.name == "csv" || option.name == "text") {
    const std::string& value = option.name == "format" ? option.value : option.name;
    return "FORMAT " + duckdb::SQLString::ToString(value);
  }
  static constexpr std::array<std::pair<const char*, const char*>, 5> kPrefixed = {
      std::pair{"delimiter", "DELIMITER "}, std::pair{"quote", "QUOTE "},
      std::pair{"escape", "ESCAPE "},       std::pair{"null", "NULL "},
      std::pair{"encoding", "ENCODING "},
  };
  std::string rebuilt;
  for (const auto& [name, prefix] : kPrefixed) {
    if (option.name == name) {
      rebuilt += prefix;
      break;
    }
  }
  return rebuilt + duckdb::SQLString::ToString(option.value);
}

std::optional<std::string> RewriteFileCopyHeaderDefault(std::string_view sql,
                                                        const CopySyntax& syntax) {
  if (!syntax.accepted) {
    return std::nullopt;
  }
  const CopyRequest& statement = syntax.statement;
  if (statement.direction != CopyDirection::ToFile &&
      statement.direction != CopyDirection::FromFile) {
    return std::nullopt;
  }
  if (syntax.header_explicit) {
    return std::nullopt;
  }
  const bool csv = ResolvedCopyFormatIsCsv(syntax);
  if (!csv) {
    return std::nullopt;
  }
  if (syntax.parenthesized) {
    std::string rewritten(sql.substr(0, syntax.options_end));
    if (!syntax.options.empty()) {
      rewritten += ", ";
    }
    rewritten += "HEADER false";
    rewritten.append(sql.substr(syntax.options_end));
    return rewritten;
  }
  const size_t text_end = TrimmedEnd(sql, syntax.options_at);
  const std::string before(sql.substr(0, text_end));
  if (syntax.options.empty()) {
    std::string rewritten = before;
    rewritten += " (HEADER false)";
    rewritten.append(sql.substr(syntax.options_at));
    return rewritten;
  }
  std::string rebuilt;
  for (const ParsedOption& option : syntax.options) {
    if (!RebuildableCopyOption(option, statement.direction)) {
      return std::nullopt;
    }
    if (!rebuilt.empty()) {
      rebuilt += ", ";
    }
    rebuilt += RebuiltCopyOption(option);
  }
  rebuilt += ", HEADER false";
  return before + " (" + rebuilt + ")";
}

}
