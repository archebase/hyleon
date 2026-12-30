#include "hyleon/pgwire/pg_compat.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <duckdb/parser/simplified_token.hpp>

#include "../detail/compat_rewrite_internal.hpp"
#include "../detail/compat_sql_tokens.hpp"
#include "../detail/session_scan.hpp"
#include "../detail/session_settings.hpp"
#include "../detail/sql_escapes.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/pg_settings_catalog.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
using namespace ::hyleon::common::bytes;

namespace hyleon::pgwire {

using namespace detail;

namespace detail {

size_t SkipBlankTokens(const TokenView& tokens, size_t token) {
  while (token < tokens.size() && StartsWithSpace(tokens[token].text)) {
    token++;
  }
  return token;
}

std::optional<size_t> FindCurrentSettingOpen(const TokenView& tokens, const Words& words,
                                             size_t token) {
  if (!tokens[token].word || words.OfToken(token) >= words.text.size()) {
    return std::nullopt;
  }
  if (words.text[words.OfToken(token)] != "current_setting") {
    return std::nullopt;
  }
  const size_t open = SkipBlankTokens(tokens, token + 1);
  if (open >= tokens.size() || tokens[open].text != "(") {
    return std::nullopt;
  }
  return open;
}

std::optional<std::string> DecodeSettingName(const TokenView& tokens, size_t open) {
  const size_t name_token = SkipBlankTokens(tokens, open + 1);
  if (name_token >= tokens.size()) {
    return std::nullopt;
  }
  const std::string_view name_text = tokens[name_token].text;
  if (!IsQuotedSqlString(name_text)) {
    return std::nullopt;
  }
  std::string name;
  if (!DecodeSqlLiteral(name_text, SqlLiteralKind::String, name)) {
    return std::nullopt;
  }
  return name;
}

std::optional<std::string> LookupSetting(const RewriteScope& scope, std::string_view name) {
  if (scope.setting_value) {
    return scope.setting_value(name);
  }
  if (scope.settings == nullptr) {
    return std::nullopt;
  }
  for (const auto& setting : *scope.settings) {
    if (EqualFold(setting.first, name)) {
      return setting.second;
    }
  }
  return std::nullopt;
}

std::optional<std::pair<size_t, size_t>> CurrentSettingSpan(std::string_view rewritten_sql,
                                                            const TokenView& tokens, size_t token,
                                                            size_t open) {
  const size_t close = FindMatchingParen(rewritten_sql, tokens[open].begin);
  if (close == std::string_view::npos || close <= tokens[open].begin) {
    return std::nullopt;
  }
  size_t begin = token;
  if (begin >= 2 && tokens[begin - 1].text == "." && tokens[begin - 2].word) {
    begin -= 2;
  }
  size_t close_token = open + 1;
  while (close_token < tokens.size() && tokens[close_token].begin < close) {
    close_token++;
  }
  if (close_token >= tokens.size() || tokens[close_token].text != ")") {
    return std::nullopt;
  }
  return std::make_pair(begin, close_token);
}

bool IsConfigContentToken(const Token& token);
std::vector<std::size_t> ContentTokens(const TokenView& tokens, size_t begin, size_t end);
bool DecodeConfigString(const TokenView& tokens, size_t token, std::string& value);

bool SplitCallArguments(const TokenView& tokens, size_t open, size_t close,
                        std::vector<std::pair<size_t, size_t>>& ranges) {
  size_t range_begin = open + 1;
  for (size_t index = open + 1; index <= close; index++) {
    if (index == close || (tokens[index].text == "," && !tokens[index].word)) {
      ranges.emplace_back(range_begin, index);
      range_begin = index + 1;
      continue;
    }
    if (tokens[index].text == "(") {
      const size_t partner = tokens.PairOf(index);
      if (partner == SqlTokens::kMissing || partner > close) {
        return false;
      }
      index = partner;
    }
  }
  return true;
}

bool DecodeMissingOk(const TokenView& tokens, const std::pair<size_t, size_t>& range,
                     bool& missing_ok) {
  const std::vector<std::size_t> content = ContentTokens(tokens, range.first, range.second);
  if (content.size() != 1) {
    return false;
  }
  std::string text;
  if (!DecodeConfigString(tokens, content[0], text)) {
    text = std::string(tokens[content[0]].text);
  }
  const std::optional<bool> parsed = ParseBoolTextOption(text);
  if (!parsed.has_value()) {
    return false;
  }
  missing_ok = *parsed;
  return true;
}

bool RewriteSessionSettings(std::string_view rewritten_sql, TokenView& tokens, const Words& words,
                            const RewriteScope& scope, std::vector<bool>& dropped,
                            SqlRewriteErrorOutlet failure) {
  if (scope.settings == nullptr) {
    return false;
  }
  bool changed = false;
  for (size_t token = 0; token < tokens.size(); token++) {
    const auto open = FindCurrentSettingOpen(tokens, words, token);
    if (!open) {
      continue;
    }
    const auto name = DecodeSettingName(tokens, *open);
    if (!name) {
      continue;
    }
    auto value = LookupSetting(scope, *name);
    std::string replacement;
    const size_t close = tokens.PairOf(*open);
    if (close == SqlTokens::kMissing || tokens[close].text != ")") {
      continue;
    }
    if (value) {
      replacement = duckdb::SQLString::ToString(value.value());
    } else {
      std::vector<std::pair<size_t, size_t>> ranges;
      if (!SplitCallArguments(tokens, *open, close, ranges) || ranges.size() != 2) {
        continue;
      }
      bool missing_ok = false;
      if (!DecodeMissingOk(tokens, ranges[1], missing_ok)) {
        continue;
      }
      const bool known = FindPgSettingMetadata(*name) != nullptr || FindSetting(*name) != nullptr;
      if (known) {
        replacement = "current_setting(" + duckdb::SQLString::ToString(*name) + ")";
      } else if (missing_ok) {
        replacement = "NULL::VARCHAR";
      } else {
        ReportRewriteFailure(failure, "unrecognized configuration parameter \"" + *name + "\"",
                             "42704");
        return false;
      }
    }
    const auto span = CurrentSettingSpan(rewritten_sql, tokens, token, *open);
    if (!span) {
      continue;
    }
    const auto [begin, last] = span.value();
    for (size_t cursor = begin; cursor <= last; cursor++) {
      dropped[cursor] = true;
    }
    dropped[begin] = false;
    tokens[begin].end = tokens[last].end;
    tokens.SetText(begin, replacement);
    tokens[begin].word = false;
    changed = true;
  }
  return changed;
}
bool IsConfigContentToken(const Token& token) {
  if (token.text.empty() || StartsWithSpace(token.text)) {
    return false;
  }
  return !token.text.starts_with("--") && !token.text.starts_with("/*");
}

std::vector<std::size_t> ContentTokens(const TokenView& tokens, size_t begin, size_t end) {
  std::vector<std::size_t> content;
  for (size_t index = begin; index < end; index++) {
    if (IsConfigContentToken(tokens[index])) {
      content.push_back(index);
    }
  }
  return content;
}

bool DecodeConfigString(const TokenView& tokens, size_t token, std::string& value) {
  if (!IsQuotedSqlString(tokens[token].text)) {
    return false;
  }
  return DecodeSqlLiteral(tokens[token].text, SqlLiteralKind::String, value);
}

bool RewriteSetConfigCalls(TokenView& tokens, const RewriteScope& scope, std::vector<bool>& dropped,
                           SqlRewriteErrorOutlet failure) {
  if (!scope.set_config) {
    return false;
  }
  bool changed = false;
  for (size_t token = 0; token < tokens.size(); token++) {
    if (!tokens[token].word || tokens[token].folded != "set_config") {
      continue;
    }
    const size_t open = SkipBlankTokens(tokens, token + 1);
    if (open >= tokens.size() || tokens[open].text != "(") {
      continue;
    }
    const size_t close = tokens.PairOf(open);
    if (close == SqlTokens::kMissing || tokens[close].text != ")") {
      continue;
    }
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t range_begin = open + 1;
    bool valid = true;
    for (size_t index = open + 1; index <= close; index++) {
      if (index == close || (tokens[index].text == "," && !tokens[index].word)) {
        ranges.emplace_back(range_begin, index);
        range_begin = index + 1;
        continue;
      }
      if (tokens[index].text == "(") {
        const size_t partner = tokens.PairOf(index);
        if (partner == SqlTokens::kMissing || partner > close) {
          valid = false;
          break;
        }
        index = partner;
      }
    }
    if (!valid || ranges.size() < 2 || ranges.size() > 3) {
      continue;
    }
    const std::vector<std::size_t> name_tokens =
        ContentTokens(tokens, ranges[0].first, ranges[0].second);
    const std::vector<std::size_t> value_tokens =
        ContentTokens(tokens, ranges[1].first, ranges[1].second);
    if (name_tokens.size() != 1 || value_tokens.size() != 1) {
      continue;
    }
    std::string name;
    if (!DecodeConfigString(tokens, name_tokens[0], name)) {
      continue;
    }
    std::string value;
    if (!DecodeConfigString(tokens, value_tokens[0], value)) {
      value = std::string(tokens[value_tokens[0]].text);
    }
    bool is_local = false;
    if (ranges.size() == 3) {
      const std::vector<std::size_t> local_tokens =
          ContentTokens(tokens, ranges[2].first, ranges[2].second);
      if (local_tokens.size() != 1) {
        continue;
      }
      std::string local_text;
      if (!DecodeConfigString(tokens, local_tokens[0], local_text)) {
        local_text = std::string(tokens[local_tokens[0]].text);
      }
      const std::optional<bool> parsed = ParseBoolTextOption(local_text);
      if (!parsed.has_value()) {
        continue;
      }
      is_local = *parsed;
    }
    std::string result;
    const std::optional<SqlRewriteFailure> rejected =
        scope.set_config(name, value, is_local, result);
    if (rejected.has_value()) {
      if (failure != nullptr) {
        if (!failure->has_value()) {
          *failure = *rejected;
        }
        return false;
      }
      throw SqlRewriteErrorSignal(*rejected);
    }
    size_t begin = token;
    if (begin >= 2 && tokens[begin - 1].text == "." && tokens[begin - 2].word) {
      begin -= 2;
    }
    for (size_t cursor = begin; cursor <= close; cursor++) {
      dropped[cursor] = true;
    }
    dropped[begin] = false;
    tokens[begin].end = tokens[close].end;
    tokens.SetText(begin, duckdb::SQLString::ToString(result));
    tokens[begin].word = false;
    changed = true;
    token = close;
  }
  return changed;
}

namespace {

bool StartsWithWord(std::string_view text, const char* word_literal) {
  const std::string_view word(word_literal);
  const std::string_view trimmed = TrimSpace(text);
  if (!StartsWithFold(trimmed, word)) {
    return false;
  }
  return trimmed.size() == word.size() || StartsWithSpace(trimmed.substr(word.size())) ||
         trimmed[word.size()] == ',';
}

std::vector<std::string_view> SplitExplainOptions(std::string_view options) {
  return SplitTopLevel(options, ',', true);
}

}

std::string RewriteExplainTiming(std::string_view sql) {
  constexpr std::string_view kKeyword = "explain";
  size_t index = 0;
  index = SkipSpace(sql, index);
  if (!StartsWithFold(sql.substr(index), kKeyword)) {
    return {};
  }
  index = SkipSpace(sql, index + kKeyword.size());
  if (index >= sql.size() || sql[index] != '(') {
    return {};
  }
  const size_t open = index;
  const size_t close = FindMatchingParen(sql, open);
  if (close == std::string_view::npos) {
    return {};
  }
  const auto items = SplitExplainOptions(sql.substr(open + 1, close - open - 1));
  bool timing_off = false;
  bool timing_seen = false;
  bool has_format = false;
  std::string requested_format;
  std::vector<std::string> kept;
  for (const auto item : items) {
    const std::string_view trimmed = TrimSpace(item);
    if (trimmed.empty()) {
      continue;
    }
    if (StartsWithWord(trimmed, "timing")) {
      const std::string_view value = TrimSpace(trimmed.substr(std::string_view("timing").size()));
      const std::optional<bool> timing = ParseBoolText(value);
      timing_seen = true;
      timing_off = timing.has_value() && !*timing;
      continue;
    }
    if (StartsWithWord(trimmed, "format")) {
      has_format = true;
      requested_format.assign(trimmed);
      continue;
    }
    kept.emplace_back(trimmed);
  }
  if (!timing_seen) {
    return {};
  }
  if (timing_off) {
    kept.emplace_back("FORMAT 'tree_notiming'");
  } else if (has_format) {
    kept.emplace_back(requested_format);
  } else {
    kept.emplace_back("FORMAT 'tree'");
  }
  std::string rewritten(sql.substr(0, open + 1));
  for (size_t item = 0; item < kept.size(); item++) {
    if (item > 0) {
      rewritten += ", ";
    }
    rewritten += kept[item];
  }
  rewritten += sql.substr(close);
  return rewritten;
}

}

std::optional<std::string> RewriteUseSystem(std::string_view sql) {
  const std::string statement = TrimTrailingSemicolons(sql);
  const auto lowered = FoldAscii(statement);
  if (!::hyleon::common::bytes::HasPrefix(lowered, "use ")) {
    return std::nullopt;
  }
  const auto target = std::string_view(statement).substr(SkipSpace(statement, 4));
  const auto target_lower = FoldAscii(target);
  if (target_lower != "system" && target_lower != "system.pg_catalog" &&
      target_lower != "system.information_schema" && target_lower != "system.main") {
    return std::nullopt;
  }
  std::string schema = "pg_catalog";
  if (target_lower == "system.information_schema") {
    schema = "information_schema";
  } else if (target_lower == "system.main") {
    schema = "main";
  }
  return "SET search_path = 'system." + schema + "'";
}

std::optional<std::string> RewriteShowTransactionIsolation(std::string_view sql) {
  const std::string statement = TrimTrailingSemicolons(sql);
  const std::string_view trimmed = TrimSpace(statement);
  if (FoldAscii(trimmed) == "show transaction isolation level" ||
      FoldAscii(trimmed) == "show session characteristics as transaction isolation level") {
    return std::string("SHOW transaction_isolation");
  }
  return std::nullopt;
}

}
