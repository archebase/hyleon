#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

#include "pgwire/identifier_char.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/pg_settings_catalog.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/session_identity.hpp"

#include "pgwire/whitespace.hpp"
#include "sql_escapes.hpp"
#include "sql_tokens.hpp"
#include "statement_text.hpp"

namespace hyleon::pgwire {

inline bool CopyFileAccessAllowed(duckdb::ClientContext& context) {
  const auto* identity = hyleon::auth::FindSessionIdentity(context);
  if (identity == nullptr || identity->admin) {
    return true;
  }
  if (identity->authenticated && identity->role_id <= 0) {
    return true;
  }
  return identity->authenticated && identity->superuser;
}

enum class SettingOwner : unsigned char {
  kSession,
  kDeployment,
  kEngine,
};

enum class SettingDefault : unsigned char {
  kLiteral,
  kApplicationName,
  kTimeZone,
  kServerVersion,
  kSessionUser,
  kSuperuser,
  kScramIterations,
  kServerVersionNum,
};

enum class SettingValidation : unsigned char {
  kNone,
  kTimeZone,
  kBoolean,
  kClientEncoding,
  kDateStyle,
  kIntervalStyle,
  kExtraFloatDigits,
  kStandardConformingStrings,
  kPgBool,
  kPgInteger,
  kPgReal,
  kPgEnum,
};

struct SettingDefinition {
  std::string_view name;
  SettingOwner owner = SettingOwner::kSession;
  SettingDefault default_kind = SettingDefault::kLiteral;
  std::string_view literal_default;
  SettingValidation validation = SettingValidation::kNone;
  bool reported = false;
  bool read_only = false;
  bool list_valued = false;
  PgSettingType value_type = PgSettingType::kString;
  PgSettingContext context = PgSettingContext::kUser;
  std::string_view boot_value = std::string_view{nullptr, 0};
  std::string_view unit = std::string_view{nullptr, 0};
  std::string_view min_value = std::string_view{nullptr, 0};
  std::string_view max_value = std::string_view{nullptr, 0};
  std::string_view enum_values = std::string_view{nullptr, 0};
  std::string_view description = std::string_view{nullptr, 0};
  std::string_view extra_desc = std::string_view{nullptr, 0};
  std::string_view category = std::string_view{nullptr, 0};
  bool show_all = true;
};

constexpr std::array<SettingDefinition, 34> kSettingDefinitions = {{
    {.name = "application_name",
     .default_kind = SettingDefault::kApplicationName,
     .literal_default = "",
     .reported = true},
    {.name = "client_encoding",
     .literal_default = "UTF8",
     .validation = SettingValidation::kClientEncoding,
     .reported = true},
    {.name = "DateStyle",
     .literal_default = "ISO, MDY",
     .validation = SettingValidation::kDateStyle,
     .reported = true},
    {.name = "IntervalStyle",
     .literal_default = "postgres",
     .validation = SettingValidation::kIntervalStyle,
     .reported = true},
    {.name = "TimeZone",
     .default_kind = SettingDefault::kTimeZone,
     .literal_default = "",
     .validation = SettingValidation::kTimeZone,
     .reported = true},
    {.name = "server_encoding", .literal_default = "UTF8", .reported = true, .read_only = true},
    {.name = "server_version",
     .default_kind = SettingDefault::kServerVersion,
     .literal_default = "",
     .reported = true,
     .read_only = true},
    {.name = "integer_datetimes", .literal_default = "on", .reported = true, .read_only = true},
    {.name = "standard_conforming_strings",
     .literal_default = "on",
     .validation = SettingValidation::kStandardConformingStrings,
     .reported = true},
    {.name = "is_superuser",
     .default_kind = SettingDefault::kSuperuser,
     .literal_default = "off",
     .reported = true,
     .read_only = true},
    {.name = "session_authorization",
     .default_kind = SettingDefault::kSessionUser,
     .literal_default = "",
     .reported = true,
     .read_only = true},
    {.name = "default_transaction_read_only",
     .literal_default = "off",
     .validation = SettingValidation::kBoolean,
     .reported = true},
    {.name = "in_hot_standby", .literal_default = "off", .reported = true, .read_only = true},
    {.name = "scram_iterations",
     .default_kind = SettingDefault::kScramIterations,
     .literal_default = "",
     .reported = true,
     .read_only = true},
    {.name = "extra_float_digits",
     .literal_default = "1",
     .validation = SettingValidation::kExtraFloatDigits},
    {.name = "server_version_num",
     .default_kind = SettingDefault::kServerVersionNum,
     .literal_default = "",
     .read_only = true},
    {.name = "max_identifier_length", .literal_default = "63", .read_only = true},
    {.name = "search_path",
     .owner = SettingOwner::kEngine,
     .literal_default = "",
     .list_valued = true},
    {.name = "hyleon_metadata_backend", .owner = SettingOwner::kDeployment, .literal_default = ""},
    {.name = "hyleon_metadata_path", .owner = SettingOwner::kDeployment, .literal_default = ""},
    {.name = "hyleon_metadata_dsn", .owner = SettingOwner::kDeployment, .literal_default = ""},
    {.name = "hyleon_metadata_pool_size",
     .owner = SettingOwner::kDeployment,
     .literal_default = ""},
    {.name = "lance_writer_cache_enabled",
     .owner = SettingOwner::kDeployment,
     .literal_default = "",
     .read_only = true},
    {.name = "lance_writer_cache_max_entries",
     .owner = SettingOwner::kDeployment,
     .literal_default = "",
     .read_only = true},
    {.name = "active_grammar_extensions",
     .owner = SettingOwner::kDeployment,
     .literal_default = ""},
    {.name = "jit", .literal_default = "off", .validation = SettingValidation::kPgBool},
    {.name = "role", .literal_default = "none", .read_only = true},
}};

const std::vector<SettingDefinition>& SettingDefinitions();

const SettingDefinition* FindSetting(std::string_view name);

bool ContextAllowsSetting(const SettingDefinition& definition, bool is_superuser,
                          std::string& sqlstate, std::string& message);

bool ParseSettingValue(const SettingDefinition& definition, std::string_view raw,
                       std::string& base_value, std::string& display_value, std::string& error);

std::string FormatSettingDisplay(const SettingDefinition& definition, std::string_view base_value);

std::string EffectiveSettingDefault(const SettingDefinition& definition);

inline auto SessionSettings() {
  return SettingDefinitions() | std::views::filter([](const SettingDefinition& definition) {
           return definition.owner == SettingOwner::kSession;
         });
}

inline auto MutableSessionSettings() {
  return SettingDefinitions() | std::views::filter([](const SettingDefinition& definition) {
           return definition.owner == SettingOwner::kSession && !definition.read_only &&
                  definition.context == PgSettingContext::kUser;
         });
}

inline auto ReportedSettings() {
  return SettingDefinitions() | std::views::filter([](const SettingDefinition& definition) {
           return definition.reported;
         });
}

inline std::string_view CanonicalSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->owner == SettingOwner::kSession ? definition->name
                                                                              : std::string_view();
}

inline bool IsReportedSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->reported;
}

inline bool IsListValuedSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->list_valued;
}

inline std::string QuoteSettingValue(std::string_view value) {
  std::string quoted;
  AppendQuoteDoubled(value, '\'', quoted);
  return quoted;
}

inline std::string SetTimeZoneSql(std::string_view zone) {
  return "SET TimeZone=" + duckdb::SQLString::ToString(std::string(zone));
}

inline bool IsReadOnlySetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->read_only;
}

inline bool IsDeploymentOwnedSetting(std::string_view name) {
  const SettingDefinition* const definition = FindSetting(name);
  return definition != nullptr && definition->owner == SettingOwner::kDeployment;
}

inline uint32_t ServerVersionNumOf(uint32_t major, uint32_t minor) {
  return major * 10000 + minor;
}

inline uint32_t ParseServerVersionNum(std::string_view version) {
  const size_t dot = version.find('.');
  const std::string_view major_text = version.substr(0, dot);
  const std::string_view minor_text =
      dot == std::string_view::npos ? std::string_view() : version.substr(dot + 1);
  uint32_t major = 0;
  if (!major_text.empty() && !ParseDecimalInteger(major_text, major)) {
    return 0;
  }
  uint32_t minor = 0;
  if (!minor_text.empty() && !ParseDecimalInteger(minor_text, minor)) {
    return 0;
  }
  return ServerVersionNumOf(major, minor);
}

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
  kEnd,
  kWord,
  kQuotedIdentifier,
  kString,
  kDollarQuoted,
  kSymbol,
};

struct SqlLexeme {
  SqlLexemeKind kind = SqlLexemeKind::kEnd;
  std::string_view text;
  size_t end = 0;

  [[nodiscard]] bool IsSymbol(char symbol) const {
    return kind == SqlLexemeKind::kSymbol && text.size() == 1 && text[0] == symbol;
  }
};

inline SqlLexeme NextLexeme(std::string_view sql, size_t& pos) {
  pos = SkipTrivia(sql, pos);
  if (pos >= sql.size()) {
    return SqlLexeme{SqlLexemeKind::kEnd, {}, sql.size()};
  }
  const size_t start = pos;
  const char first = sql[pos];
  if (first == '\'' || first == '"') {
    const bool literal = first == '\'';
    pos = literal ? SkipQuotedLiteral(sql, pos) : ScanQuoted(sql, pos, true, false).end;
    return SqlLexeme{literal ? SqlLexemeKind::kString : SqlLexemeKind::kQuotedIdentifier,
                     sql.substr(start, pos - start), pos};
  }
  if (first == '$') {
    const size_t dollar_quoted = SkipDollarQuoted(sql, pos);
    if (dollar_quoted > pos + 1) {
      pos = dollar_quoted;
      return SqlLexeme{SqlLexemeKind::kDollarQuoted, sql.substr(start, pos - start), pos};
    }
  }
  if (IsIdentifierChar(first)) {
    while (pos < sql.size() && IsIdentifierChar(sql[pos])) {
      pos++;
    }
    return SqlLexeme{SqlLexemeKind::kWord, sql.substr(start, pos - start), pos};
  }
  pos++;
  return SqlLexeme{SqlLexemeKind::kSymbol, sql.substr(start, 1), pos};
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

inline bool UnquoteSettingValue(std::string_view value, std::string& unquoted) {
  unquoted.clear();
  return DecodeSqlLiteral(TrimSpace(value), SqlLiteralKind::kString, unquoted);
}

inline std::string EncodeSettingList(const std::vector<std::string>& elements) {
  std::string encoded;
  for (const auto& element : elements) {
    if (!encoded.empty()) {
      encoded.push_back(',');
    }
    if (element.find_first_of(".,\"") == std::string::npos) {
      encoded += element;
      continue;
    }
    AppendQuotedIdentifier(element, encoded);
  }
  return encoded;
}

inline bool SplitSettingList(std::string_view value, std::vector<std::string>& elements) {
  elements.clear();
  for (const auto& piece : SplitTopLevel(value, ',')) {
    std::string element;
    if (!UnquoteSettingValue(piece, element)) {
      return false;
    }
    elements.push_back(std::move(element));
  }
  return true;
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

inline bool IsDdlModifier(std::string_view word) {
  return EqualFold(word, "OR") || EqualFold(word, "REPLACE") || EqualFold(word, "TEMP") ||
         EqualFold(word, "TEMPORARY") || EqualFold(word, "UNLOGGED") || EqualFold(word, "GLOBAL") ||
         EqualFold(word, "LOCAL") || EqualFold(word, "UNIQUE");
}

inline bool IsSessionStatementKeyword(std::string_view keyword) {
  return EqualFold(keyword, "SET") || EqualFold(keyword, "RESET") || EqualFold(keyword, "SHOW") ||
         EqualFold(keyword, "DISCARD");
}

inline std::string SessionVariableTag(const StatementText& text) {
  if (text.FirstIs("DISCARD")) {
    return "DISCARD ALL";
  }
  if (text.FirstIs("SET")) {
    return "SET";
  }
  if (text.FirstIs("RESET")) {
    return "RESET";
  }
  return "SHOW";
}

inline constexpr size_t kFlushThreshold = MAX_PENDING_REPLY_BYTES;

inline bool ReplyBufferFull(size_t pending_bytes) {
  return pending_bytes >= MAX_PENDING_REPLY_BYTES;
}

inline int16_t ResultFormatAt(const std::vector<int16_t>& result_formats, size_t column) {
  if (result_formats.empty()) {
    return FORMAT_TEXT;
  }
  return result_formats.size() == 1 ? result_formats[0] : result_formats[column];
}

inline std::string DeferredMetadataMessage() {
  return "the result columns of this statement are known only when it executes, so it cannot be "
         "described before it runs";
}

inline std::string ResultFormatCountMessage(size_t formats, size_t columns) {
  return "bind message has " + std::to_string(formats) + " result formats but query has " +
         std::to_string(columns) + " columns";
}

inline std::vector<FieldDescription> FieldsWithResultFormats(
    const std::vector<FieldDescription>& fields, const std::vector<int16_t>& result_formats) {
  if (result_formats.empty()) {
    return fields;
  }
  std::vector<FieldDescription> described = fields;
  for (size_t i = 0; i < described.size(); i++) {
    described[i].format = ResultFormatAt(result_formats, i);
  }
  return described;
}

}
