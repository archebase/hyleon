#include "hyleon/pgwire/pg_compat.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <duckdb/parser/simplified_token.hpp>

#include "../detail/compat_rewrite_internal.hpp"
#include "../detail/compat_sql_tokens.hpp"
#include "../detail/sql_escapes.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/text/whitespace.hpp"

namespace hyleon::pgwire {

using namespace detail;

std::optional<std::string> DomainRegistry::Find(std::string_view catalog,
                                                std::string_view name) const {
  for (const Entry& entry : entries_) {
    if (entry.catalog == catalog && entry.name == name) {
      return entry.base;
    }
  }
  return std::nullopt;
}

std::optional<std::string> DomainRegistry::Apply(const DomainChange& change) {
  for (auto entry = entries_.begin(); entry != entries_.end(); entry++) {
    if (entry->catalog == change.catalog && entry->name == change.name) {
      const std::optional<std::string> previous = entry->base;
      if (change.drop) {
        entries_.erase(entry);
      } else {
        entry->base = change.base;
      }
      return previous;
    }
  }
  if (change.drop) {
    return std::nullopt;
  }
  if (entries_.size() >= kMaxEntries) {
    entries_.erase(entries_.begin());
  }
  entries_.push_back(Entry{change.catalog, change.name, change.base});
  return std::nullopt;
}

void DomainRegistry::Revert(const DomainChange& change,
                            const std::optional<std::string>& previous) {
  for (auto entry = entries_.begin(); entry != entries_.end(); entry++) {
    if (entry->catalog == change.catalog && entry->name == change.name) {
      if (previous.has_value()) {
        entry->base = *previous;
      } else {
        entries_.erase(entry);
      }
      return;
    }
  }
  if (!previous.has_value()) {
    return;
  }
  if (entries_.size() >= kMaxEntries) {
    entries_.erase(entries_.begin());
  }
  entries_.push_back(Entry{change.catalog, change.name, *previous});
}

size_t DomainRegistry::Size() const {
  return entries_.size();
}

namespace detail {

struct TokenRange {
  size_t open = 0;
  size_t close = 0;
};

bool ReadNameList(const TokenView& tokens, TokenRange range, std::vector<std::string>& out) {
  std::string name;
  for (size_t token = range.open + 1; token <= range.close; token++) {
    const bool last = token == range.close;
    if (!last && tokens[token].text != ",") {
      if (!StartsWithSpace(tokens[token].text)) {
        name += tokens[token].text;
      }
      continue;
    }
    if (name.empty()) {
      return false;
    }
    out.push_back(name);
    name.clear();
  }
  return !out.empty();
}

bool TryRewriteLikeClause(TokenView& tokens, const Words& words, std::vector<bool>& dropped) {
  const size_t count = words.text.size();
  size_t cursor = 0;
  if (count < 4 || words.text[cursor] != "create") {
    return false;
  }
  cursor++;
  while (cursor < count && (words.text[cursor] == "global" || words.text[cursor] == "local" ||
                            words.text[cursor] == "temp" || words.text[cursor] == "temporary" ||
                            words.text[cursor] == "unlogged")) {
    cursor++;
  }
  if (cursor >= count || words.text[cursor] != "table") {
    return false;
  }
  const size_t table_word = cursor;
  cursor++;
  if (cursor + 2 < count && words.text[cursor] == "if" && words.text[cursor + 1] == "not" &&
      words.text[cursor + 2] == "exists") {
    cursor += 3;
  }
  if (cursor + 1 >= count) {
    return false;
  }
  size_t open_token = words.position[table_word] + 1;
  while (open_token < tokens.size() && tokens[open_token].text != "(") {
    open_token++;
  }
  const size_t close_token = tokens.PairOf(open_token);
  if (close_token >= tokens.size()) {
    return false;
  }
  size_t first = open_token + 1;
  while (first < close_token && StartsWithSpace(tokens[first].text)) {
    first++;
  }
  if (first >= close_token || !tokens[first].word || tokens[first].folded != "like") {
    return false;
  }
  size_t source = first + 1;
  while (source < close_token && StartsWithSpace(tokens[source].text)) {
    source++;
  }
  size_t source_end = source;
  while (source_end < close_token && tokens[source_end].text != "," &&
         tokens[source_end].folded != "including" && tokens[source_end].folded != "excluding") {
    source_end++;
  }
  if (source_end == source) {
    return false;
  }
  size_t after = source_end;
  while (after < close_token && StartsWithSpace(tokens[after].text)) {
    after++;
  }
  if (after < close_token) {
    return false;
  }
  std::string source_text;
  for (size_t index = source; index < source_end; index++) {
    source_text += tokens[index].text;
  }
  tokens.SetText(open_token, " AS SELECT * FROM " + source_text + " LIMIT 0");
  tokens[open_token].word = false;
  tokens[open_token].end = tokens[close_token].end;
  for (size_t index = open_token + 1; index <= close_token; index++) {
    dropped[index] = true;
  }
  return true;
}

bool DropOnCommitClause([[maybe_unused]] const TokenView& tokens, const Words& words,
                        std::vector<bool>& dropped, bool& drop) {
  bool dropped_clause = false;
  for (size_t index = 0; index + 2 < words.text.size(); index++) {
    if (words.text[index] != "on" || words.text[index + 1] != "commit") {
      continue;
    }
    const bool drops = words.text[index + 2] == "drop" ||
                       (index + 3 < words.text.size() && words.text[index + 2] == "delete" &&
                        words.text[index + 3] == "rows");
    if (!drops) {
      continue;
    }
    const size_t last = index + (words.text[index + 2] == "drop" ? 2 : 3);
    for (size_t token = words.position[index]; token < words.position[last] + 1; token++) {
      dropped[token] = true;
    }
    drop = words.text[index + 2] == "drop";
    dropped_clause = true;
    index = last;
  }
  return dropped_clause;
}

bool CreatesTemporaryTable(const Words& words) {
  if (words.text.empty() || words.text[0] != "create") {
    return false;
  }
  bool temporary = false;
  for (const std::string& word : words.text) {
    if (word == "table") {
      return temporary;
    }
    temporary = temporary || word == "temp" || word == "temporary";
  }
  return false;
}

std::string QuoteIdentifier(std::string_view name) {
  std::string quoted;
  AppendQuotedIdentifier(name, quoted);
  return quoted;
}

std::string CreateTableName(const TokenView& tokens, const Words& words) {
  for (size_t index = 0; index + 1 < words.text.size(); index++) {
    if (words.text[index] != "table") {
      continue;
    }
    size_t token = words.position[index] + 1;
    while (token < tokens.size()) {
      if (StartsWithSpace(tokens[token].text)) {
        token++;
        continue;
      }
      const std::string& lowered = tokens[token].folded;
      if (lowered == "if" || lowered == "not" || lowered == "exists") {
        token++;
        continue;
      }
      break;
    }
    std::string name;
    while (token < tokens.size() && !StartsWithSpace(tokens[token].text) &&
           tokens[token].text != "(") {
      if (tokens[token].text == ".") {
        name.clear();
      } else {
        name = tokens[token].text;
      }
      token++;
    }
    std::string unquoted;
    (void)DecodeSqlLiteral(name, SqlLiteralKind::Identifier, unquoted);
    return unquoted;
  }
  return {};
}

struct InsertSourceScan {
  size_t columns_open = 0;
  size_t columns_close = 0;
  size_t source_keyword = 0;
  size_t target_last = 0;
  bool has_column_list = false;
};

size_t FindConflictWord(const TokenView& tokens, const Words& words) {
  const size_t count = words.text.size();
  for (size_t token = 0; token < tokens.size(); token++) {
    const size_t close = tokens.PairOf(token);
    if (close < tokens.size()) {
      token = close;
      continue;
    }
    if (!tokens[token].word || tokens[token].folded != "on") {
      continue;
    }
    auto next = std::find(words.position.begin(), words.position.end(), token);
    if (next == words.position.end()) {
      continue;
    }
    const size_t word = static_cast<size_t>(next - words.position.begin());
    if (word + 1 < count && words.text[word + 1] == "conflict") {
      return word;
    }
  }
  return count;
}

bool HasReturningWord(const TokenView& tokens) {
  return std::ranges::any_of(
      tokens, [](const Token& token) { return token.word && token.folded == "returning"; });
}

bool ScanInsertSource(const TokenView& tokens, const Words& words, size_t conflict,
                      InsertSourceScan& scan) {
  const size_t size = tokens.size();
  scan.columns_open = size;
  scan.columns_close = size;
  scan.source_keyword = size;
  for (size_t token = words.position[2]; token < words.position[conflict]; token++) {
    if (tokens[token].text == "(") {
      scan.columns_open = token;
      break;
    }
    if (tokens[token].word) {
      const std::string& word = tokens[token].folded;
      if (word == "values" || word == "select" || word == "with" || word == "default") {
        scan.source_keyword = token;
        break;
      }
    }
  }
  scan.target_last = scan.columns_open < size ? scan.columns_open : scan.source_keyword;
  if (scan.target_last >= size) {
    return false;
  }
  scan.has_column_list = scan.columns_open < size;
  if (!scan.has_column_list) {
    return true;
  }
  scan.columns_close = tokens.PairOf(scan.columns_open);
  return scan.columns_close < size;
}

std::string CollectText(const TokenView& tokens, size_t begin, size_t end) {
  std::string text;
  for (size_t token = begin; token < end; token++) {
    text += tokens[token].text;
  }
  return text;
}

std::string FindMergeReference(const TokenView& tokens, const Words& words, size_t target_last) {
  std::string reference;
  for (size_t word = 2; word < words.text.size(); word++) {
    const size_t token = words.position[word];
    if (token >= target_last) {
      break;
    }
    if (tokens[token].word) {
      reference = tokens[token].text;
      if (tokens[token].folded == "as") {
        reference.clear();
      }
    }
  }
  return reference;
}

bool CollectMergeColumns(const TokenView& tokens, const InsertSourceScan& scan,
                         const RewriteScope& scope, const std::string& target,
                         std::vector<std::string>& columns) {
  if (scan.has_column_list) {
    return ReadNameList(tokens, TokenRange{scan.columns_open, scan.columns_close}, columns);
  }
  if (!scope.table_columns) {
    return false;
  }
  columns = scope.table_columns(target);
  if (columns.empty()) {
    if (scope.error != nullptr && scope.error->empty()) {
      *scope.error = "the columns of " + target + " could not be read";
    }
    return false;
  }
  return true;
}

std::string BuildMergeInsertValues(const std::vector<std::string>& columns) {
  std::string insert_values;
  for (const auto& column : columns) {
    if (!insert_values.empty()) {
      insert_values += ", ";
    }
    insert_values += "hyleon_src." + QuoteIdentifier(column);
  }
  return insert_values;
}

bool ReadMergeKeys(const TokenView& tokens, const Words& words, size_t conflict,
                   std::vector<std::string>& keys) {
  size_t key_open = words.position[conflict + 1] + 1;
  while (key_open < tokens.size() && StartsWithSpace(tokens[key_open].text)) {
    key_open++;
  }
  if (key_open >= tokens.size() || tokens[key_open].text != "(") {
    return false;
  }
  const size_t key_close = tokens.PairOf(key_open);
  if (key_close >= tokens.size()) {
    return false;
  }
  return ReadNameList(tokens, TokenRange{key_open, key_close}, keys);
}

std::string BuildMergeCondition(const std::vector<std::string>& keys,
                                const std::string& reference) {
  std::string condition;
  for (const auto& key : keys) {
    const std::string quoted = QuoteIdentifier(key);
    if (!condition.empty()) {
      condition += " AND ";
    }
    condition += reference;
    condition.push_back('.');
    condition += quoted;
    condition += " = hyleon_src.";
    condition += quoted;
  }
  return condition;
}

std::string CopyMergeWords(const TokenView& tokens, const Words& words, size_t first, size_t last) {
  const size_t count = words.text.size();
  std::string out;
  for (size_t index = first; index < last; index++) {
    const size_t begin = words.position[index];
    size_t end = tokens.size();
    if (index + 1 < last) {
      end = words.position[index + 1];
    } else if (last < count) {
      end = words.position[last];
    }
    for (size_t token = begin; token < end; token++) {
      if (tokens[token].word && tokens[token].folded == "excluded") {
        out += "hyleon_src";
        continue;
      }
      out += tokens[token].text;
    }
  }
  return out;
}

bool BuildMatchedClause(const TokenView& tokens, const Words& words, size_t after_conflict,
                        std::string& matched) {
  const size_t count = words.text.size();
  size_t action = after_conflict;
  while (action < count && words.text[action] != "do") {
    action++;
  }
  if (action + 1 >= count) {
    return false;
  }
  if (words.text[action + 1] == "nothing") {
    matched = "WHEN MATCHED THEN DO NOTHING";
    return true;
  }
  if (words.text[action + 1] != "update") {
    return false;
  }
  action += 2;
  if (action >= count || words.text[action] != "set") {
    return false;
  }
  action++;
  size_t set_end = count;
  for (size_t index = action; index < count; index++) {
    if (words.text[index] == "where") {
      set_end = index;
      break;
    }
  }
  if (set_end <= action) {
    return false;
  }
  matched = "WHEN MATCHED";
  if (set_end < count) {
    matched += " AND " + CopyMergeWords(tokens, words, set_end + 1, count);
  }
  matched += " THEN UPDATE SET " + CopyMergeWords(tokens, words, action, set_end);
  return true;
}

struct MergeText {
  std::string target;
  std::string source;
  std::vector<std::string> columns;
  std::string condition;
  std::string insert_values;
  std::string matched;
};

std::string BuildMergeText(const MergeText& parts) {
  const std::string columns = duckdb::StringUtil::Join(
      parts.columns, ", ",
      [](const std::string& identifier) { return QuoteIdentifier(identifier); });
  std::string merge = "MERGE INTO " + parts.target + " USING (" + parts.source +
                      ") AS hyleon_src (" + columns + ") ON (" + parts.condition + ") " +
                      parts.matched + " WHEN NOT MATCHED THEN INSERT (" + columns + ") VALUES (" +
                      parts.insert_values + ")";
  return merge;
}

bool TryRewriteOnConflict(TokenView& tokens, const Words& words, const RewriteScope& scope,
                          std::vector<bool>& dropped) {
  const size_t count = words.text.size();
  if (count < 8 || words.text[0] != "insert" || words.text[1] != "into") {
    return false;
  }
  const size_t conflict = FindConflictWord(tokens, words);
  if (conflict == count) {
    return false;
  }
  if (HasReturningWord(tokens)) {
    return false;
  }
  InsertSourceScan scan;
  if (!ScanInsertSource(tokens, words, conflict, scan)) {
    return false;
  }
  const std::string target =
      TrimSpaceCopy(CollectText(tokens, words.position[2], scan.target_last));
  if (target.empty()) {
    return false;
  }
  const std::string reference = FindMergeReference(tokens, words, scan.target_last);
  if (reference.empty()) {
    return false;
  }
  std::vector<std::string> columns;
  if (!CollectMergeColumns(tokens, scan, scope, target, columns)) {
    return false;
  }
  const std::string insert_values = BuildMergeInsertValues(columns);
  const size_t source_first = scan.has_column_list ? scan.columns_close + 1 : scan.source_keyword;
  const std::string source =
      TrimSpaceCopy(CollectText(tokens, source_first, words.position[conflict]));
  if (source.empty()) {
    return false;
  }
  const size_t after_conflict = conflict + 2;
  if (after_conflict >= count || words.text[after_conflict] == "on") {
    return false;
  }
  std::vector<std::string> keys;
  if (!ReadMergeKeys(tokens, words, conflict, keys)) {
    return false;
  }
  const std::string condition = BuildMergeCondition(keys, reference);
  std::string matched;
  if (!BuildMatchedClause(tokens, words, after_conflict, matched)) {
    return false;
  }
  MergeText parts;
  parts.target = target;
  parts.source = source;
  parts.columns = columns;
  parts.condition = condition;
  parts.insert_values = insert_values;
  parts.matched = matched;
  tokens.SetText(0, BuildMergeText(parts));
  for (size_t token = 0; token < tokens.size(); token++) {
    dropped[token] = token != 0;
  }
  tokens[0].word = false;
  return true;
}

}

}
