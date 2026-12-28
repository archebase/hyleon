#include "pgwire/pg_compat.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <duckdb/parser/simplified_token.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "explain_compat.hpp"
#include "json_compat.hpp"
#include "little_endian.hpp"
#include "numeric_compat.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/copy.hpp"
#include "pgwire/internal_catalog.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/whitespace.hpp"
#include "session_internal.hpp"
#include "sql_escapes.hpp"
#include "sql_tokens.hpp"

namespace hyleon::pgwire {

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

namespace {

struct TypeAlias {
  std::string_view name;
  std::string_view engine;
};

constexpr std::array<TypeAlias, 49> kTypeAliases = {{
    {"jsonb", "json"},
    {"serial", "integer"},
    {"bigserial", "bigint"},
    {"smallserial", "smallint"},
    {"character varying", "varchar"},
    {"national character varying", "varchar"},
    {"character", "char"},
    {"bit varying", "varchar"},
    {"bit", "varchar"},
    {"varbit", "varchar"},
    {"inet", "varchar"},
    {"cidr", "varchar"},
    {"macaddr", "varchar"},
    {"macaddr8", "varchar"},
    {"money", "varchar"},
    {"xml", "varchar"},
    {"tsvector", "varchar"},
    {"tsquery", "varchar"},
    {"hstore", "varchar"},
    {"ltree", "varchar"},
    {"citext", "varchar"},
    {"timetz", "varchar"},
    {"interval", "varchar"},
    {"name", "varchar"},
    {"oid", "varchar"},
    {"regclass", "varchar"},
    {"regtype", "varchar"},
    {"pg_lsn", "varchar"},
    {"point", "varchar"},
    {"line", "varchar"},
    {"lseg", "varchar"},
    {"box", "varchar"},
    {"path", "varchar"},
    {"polygon", "varchar"},
    {"circle", "varchar"},
    {"geometry", "varchar"},
    {"geography", "varchar"},
    {"int4range", "varchar"},
    {"int8range", "varchar"},
    {"numrange", "varchar"},
    {"tsrange", "varchar"},
    {"tstzrange", "varchar"},
    {"daterange", "varchar"},
    {"int4multirange", "varchar"},
    {"int8multirange", "varchar"},
    {"nummultirange", "varchar"},
    {"tsmultirange", "varchar"},
    {"tstzmultirange", "varchar"},
    {"datemultirange", "varchar"},
}};

struct Token {
  std::string_view text;
  bool word = false;
  std::string folded;
  size_t begin = 0;
  size_t end = 0;
};

bool StartsWithSpace(std::string_view text) {
  return !text.empty() && IsAsciiSpace(text.front());
}

bool EndsWithSpace(std::string_view text) {
  return !text.empty() && IsAsciiSpace(text.back());
}

class TokenView {
public:
  TokenView() = default;

  TokenView(std::string_view sql, const SqlTokens& tokens) {
    std::vector<std::pair<size_t, size_t>> ordered;
    ordered.reserve(tokens.items.size() + tokens.comments.size());
    for (size_t index = 0; index < tokens.items.size(); index++) {
      ordered.emplace_back(tokens.items[index].begin, index);
    }
    for (size_t index = 0; index < tokens.comments.size(); index++) {
      ordered.emplace_back(tokens.comments[index].begin, tokens.items.size() + index);
    }
    std::sort(ordered.begin(), ordered.end());
    const auto append = [this](Token token, size_t item) {
      tokens_.push_back(std::move(token));
      item_of_token_.push_back(item);
    };
    size_t cursor = 0;
    for (const auto& entry : ordered) {
      const size_t source = entry.second;
      if (entry.first > cursor) {
        const std::string_view gap = sql.substr(cursor, entry.first - cursor);
        append(Token{gap, false, FoldAscii(gap), cursor, entry.first}, SqlTokens::kMissing);
      }
      if (source < tokens.items.size()) {
        const SqlToken& token = tokens.items[source];
        const bool word = token.type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_IDENTIFIER ||
                          token.type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_KEYWORD;
        append(Token{token.text, word, token.folded, token.begin, token.end}, source);
        cursor = token.begin + token.text.size();
        continue;
      }
      const SqlToken& comment = tokens.comments[source - tokens.items.size()];
      append(Token{comment.text, false, comment.folded, comment.begin, comment.end},
             SqlTokens::kMissing);
      cursor = comment.begin + comment.text.size();
    }
    if (cursor < sql.size()) {
      const std::string_view tail = sql.substr(cursor);
      append(Token{tail, false, FoldAscii(tail), cursor, sql.size()}, SqlTokens::kMissing);
    }
    pair_.assign(tokens_.size(), SqlTokens::kMissing);
    std::vector<size_t> token_of_item(tokens.items.size(), SqlTokens::kMissing);
    for (size_t position = 0; position < tokens_.size(); position++) {
      if (item_of_token_[position] != SqlTokens::kMissing) {
        token_of_item[item_of_token_[position]] = position;
      }
    }
    for (size_t position = 0; position < tokens_.size(); position++) {
      const size_t item = item_of_token_[position];
      if (item == SqlTokens::kMissing) {
        continue;
      }
      const size_t partner = tokens.PairAt(item);
      if (partner < token_of_item.size()) {
        pair_[position] = token_of_item[partner];
      }
    }
  }

  [[nodiscard]] size_t size() const {
    return tokens_.size();
  }

  Token& operator[](size_t index) {
    return tokens_[index];
  }
  [[nodiscard]] const Token& operator[](size_t index) const {
    return tokens_[index];
  }

  void SetText(size_t index, std::string text) {
    tokens_[index].folded = FoldAscii(text);
    owned_.push_back(std::move(text));
    tokens_[index].text = owned_.back();
  }

  std::vector<Token>::iterator begin() {
    return tokens_.begin();
  }
  std::vector<Token>::iterator end() {
    return tokens_.end();
  }
  [[nodiscard]] std::vector<Token>::const_iterator begin() const {
    return tokens_.begin();
  }
  [[nodiscard]] std::vector<Token>::const_iterator end() const {
    return tokens_.end();
  }

  [[nodiscard]] size_t PairOf(size_t index) const {
    return index < pair_.size() ? pair_[index] : SqlTokens::kMissing;
  }

private:
  std::vector<Token> tokens_;
  std::deque<std::string> owned_;
  std::vector<size_t> item_of_token_;
  std::vector<size_t> pair_;
};

struct Words {
  std::vector<std::string> text;
  std::vector<size_t> position;
  std::vector<size_t> word_of_token;

  [[nodiscard]] size_t OfToken(size_t token) const {
    return token < word_of_token.size() ? word_of_token[token] : text.size();
  }
};

Words CollectWords(const TokenView& tokens) {
  Words words;
  words.word_of_token.assign(tokens.size(), words.text.size());
  for (size_t index = 0; index < tokens.size(); index++) {
    if (!tokens[index].word) {
      continue;
    }
    words.word_of_token[index] = words.text.size();
    words.text.push_back(tokens[index].folded);
    words.position.push_back(index);
  }
  return words;
}

struct TypeSpan {
  size_t begin = 0;
  size_t end = 0;
  std::string text;
  bool found = false;
};

size_t TypeArgumentsClose(const TokenView& tokens, size_t open) {
  const size_t close = tokens.PairOf(open);
  for (size_t argument = open + 1; close < tokens.size() && argument < close; argument++) {
    if (tokens[argument].word) {
      return SqlTokens::kMissing;
    }
  }
  return close;
}

std::string_view EngineTypeName(std::string_view name) {
  const auto* const alias = std::ranges::find(kTypeAliases, name, &TypeAlias::name);
  return alias == kTypeAliases.end() ? std::string_view{} : alias->engine;
}

bool IsSerialType(std::string_view name) {
  return name == "serial" || name == "bigserial" || name == "smallserial";
}

std::string SerialTypeError(std::string_view name) {
  return "column type \"" + std::string(name) +
         "\" is not supported: create the sequence with CREATE SEQUENCE, then declare the column "
         "with DEFAULT nextval('<sequence>')";
}

TypeSpan ReadType(const TokenView& tokens, const Words& words, size_t first) {
  TypeSpan span;
  if (first >= words.text.size()) {
    return span;
  }
  size_t base = first;
  if (base + 2 < words.text.size() && tokens[words.position[base + 1]].text == ".") {
    base += 2;
  }
  std::string_view engine;
  size_t matched = 0;
  for (size_t length = 3; length >= 1 && matched == 0; length--) {
    if (base + length > words.text.size()) {
      continue;
    }
    std::string candidate = words.text[base];
    bool contiguous = true;
    for (size_t step = 1; step < length; step++) {
      const size_t previous = words.position[base + step - 1];
      const size_t next = words.position[base + step];
      for (size_t token = previous + 1; token < next; token++) {
        contiguous = contiguous && StartsWithSpace(tokens[token].text);
      }
      if (!contiguous) {
        break;
      }
      candidate += " ";
      candidate += words.text[base + step];
    }
    if (!contiguous) {
      continue;
    }
    engine = EngineTypeName(candidate);
    if (!engine.empty()) {
      matched = length;
    }
  }
  if (matched == 0) {
    return span;
  }

  span.begin = words.position[first];
  span.end = words.position[base + matched - 1] + 1;
  span.found = true;
  span.text = std::string(engine);

  size_t cursor = span.end;
  while (cursor < tokens.size() && StartsWithSpace(tokens[cursor].text)) {
    cursor++;
  }
  const size_t close = TypeArgumentsClose(tokens, cursor);
  if (close < tokens.size()) {
    for (size_t argument = cursor; argument <= close; argument++) {
      span.text += tokens[argument].text;
    }
    span.end = close + 1;
    cursor = close + 1;
  }
  while (cursor + 1 < tokens.size() && tokens[cursor].text == "[" &&
         tokens[cursor + 1].text == "]") {
    span.text += "[]";
    span.end = cursor + 2;
    cursor += 2;
  }
  return span;
}

bool IsTypeTerminator(std::string_view word) {
  return word == "not" || word == "null" || word == "default" || word == "check" ||
         word == "collate" || word == "constraint" || word == "primary" || word == "unique" ||
         word == "references" || word == "generated";
}

TypeSpan ReadWrittenType(const TokenView& tokens, const Words& words, size_t first) {
  TypeSpan span;
  span.begin = words.position[first];
  const size_t word_end =
      first + 1 < words.position.size() ? words.position[first + 1] : tokens.size();
  for (size_t cursor = span.begin; cursor < tokens.size();) {
    const std::string_view text = tokens[cursor].text;
    if (text == ")" || text == ",") {
      break;
    }
    if (text == "(") {
      const size_t close = tokens.PairOf(cursor);
      if (close >= tokens.size()) {
        return TypeSpan{span.begin, span.begin, {}, false};
      }
      for (size_t argument = cursor; argument <= close; argument++) {
        span.text += tokens[argument].text;
      }
      span.end = close + 1;
      cursor = close + 1;
      continue;
    }
    if (tokens[cursor].word && (IsTypeTerminator(tokens[cursor].folded) || cursor >= word_end)) {
      break;
    }
    span.text += text;
    span.end = cursor + 1;
    cursor++;
  }
  while (EndsWithSpace(span.text)) {
    span.text.pop_back();
  }
  span.found = span.end > span.begin;
  return span;
}

void DropIdentityClause(const TokenView& tokens, const Words& words, std::vector<bool>& dropped) {
  for (size_t i = 0; i + 2 < words.text.size(); i++) {
    if (words.text[i] != "generated") {
      continue;
    }
    size_t cursor = i + 1;
    if (cursor < words.text.size() && words.text[cursor] == "always") {
      cursor++;
    } else if (cursor + 1 < words.text.size() && words.text[cursor] == "by" &&
               words.text[cursor + 1] == "default") {
      cursor += 2;
    } else {
      continue;
    }
    if (cursor + 1 >= words.text.size() || words.text[cursor] != "as" ||
        words.text[cursor + 1] != "identity") {
      continue;
    }
    cursor += 2;
    const size_t first_token = words.position[i];
    const size_t options = words.position[cursor - 1] + 1;
    const size_t close = tokens.PairOf(options);
    if (close >= tokens.size()) {
      continue;
    }
    for (size_t token = first_token; token <= close; token++) {
      dropped[token] = true;
    }
    i = cursor - 1;
  }
}

std::string Join(std::string_view sql, const TokenView& tokens, const std::vector<bool>& dropped) {
  std::string out;
  size_t cursor = 0;
  for (size_t index = 0; index < tokens.size(); index++) {
    if (dropped[index]) {
      continue;
    }
    const size_t begin = tokens[index].begin;
    if (begin > cursor) {
      out.append(sql.substr(cursor, begin - cursor));
    }
    out.append(tokens[index].text);
    cursor = tokens[index].end;
  }
  return out;
}

void ApplyType(TokenView& tokens, const TypeSpan& span, std::vector<bool>& dropped) {
  if (!span.found) {
    return;
  }
  for (size_t token = span.begin; token < span.end; token++) {
    dropped[token] = true;
  }
  dropped[span.begin] = false;
  tokens[span.begin].end = tokens[span.end > span.begin ? span.end - 1 : span.begin].end;
  tokens.SetText(span.begin, span.text);
}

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
    (void)DecodeSqlLiteral(name, SqlLiteralKind::kIdentifier, unquoted);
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
  if (!DecodeSqlLiteral(name_text, SqlLiteralKind::kString, name)) {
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
  return DecodeSqlLiteral(tokens[token].text, SqlLiteralKind::kString, value);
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

void StageDomainChange(const RewriteScope& scope, std::string_view name, std::string_view base,
                       bool drop) {
  if (scope.domain_changes == nullptr) {
    return;
  }
  scope.domain_changes->push_back(
      DomainChange{std::string(scope.catalog), std::string(name), std::string(base), drop});
}

bool StageDomainDefinition(const TokenView& tokens, const Words& words, const RewriteScope& scope) {
  if (words.text.size() < 5 || words.text[0] != "create" || words.text[1] != "domain" ||
      words.text[3] != "as") {
    return false;
  }
  TypeSpan span = ReadType(tokens, words, 4);
  if (!span.found) {
    span = ReadWrittenType(tokens, words, 4);
  }
  if (!span.found) {
    return false;
  }
  StageDomainChange(scope, words.text[2], span.text, false);
  return true;
}

bool StageDomainDrop(const TokenView& tokens, const Words& words, const RewriteScope& scope) {
  if (words.text.size() < 3 || words.text[0] != "drop" || words.text[1] != "domain") {
    return false;
  }
  size_t word = 2;
  if (words.text[word] == "if" && word + 1 < words.text.size() &&
      words.text[word + 1] == "exists") {
    word += 2;
  }
  bool staged = false;
  while (word < words.text.size()) {
    std::string_view name = words.text[word];
    word++;
    if (name == "cascade" || name == "restrict") {
      break;
    }
    if (word < words.text.size() && words.position[word] > 0 &&
        tokens[words.position[word] - 1].text == ".") {
      name = words.text[word];
      word++;
    }
    StageDomainChange(scope, name, std::string_view(), true);
    staged = true;
    if (word >= words.text.size()) {
      break;
    }
    bool comma = false;
    for (size_t token = words.position[word - 1] + 1; token < words.position[word]; token++) {
      comma = comma || tokens[token].text == ",";
    }
    if (!comma) {
      break;
    }
  }
  return staged;
}

struct TypeRewriteState {
  std::vector<bool> cast_paren = std::vector<bool>(1, false);
  size_t depth = 0;
  bool in_column_list = false;
  bool saw_column_list = false;
  int word_in_definition = 0;
  bool constraint_definition = false;
  bool after_add = false;
  int add_words = 0;
  bool after_type = false;
  bool alters = false;
  bool creates = false;
  bool changed = false;
};

void OpenTypeParen(TypeRewriteState& state, const Words& words) {
  state.depth++;
  state.cast_paren.resize(state.depth + 1, false);
  if (state.depth == 1 && !state.saw_column_list && state.creates && words.text.size() > 1 &&
      (words.text[1] == "table" || words.text[1] == "type")) {
    state.in_column_list = true;
    state.saw_column_list = true;
    state.word_in_definition = 0;
    state.constraint_definition = false;
  }
}

void CloseTypeParen(TypeRewriteState& state) {
  if (state.depth > 0) {
    state.depth--;
  }
  if (state.depth == 0) {
    state.in_column_list = false;
  }
}

void RewriteTypeDelimiter(TokenView& tokens, const Words& words, std::vector<bool>& dropped,
                          TypeRewriteState& state, size_t token) {
  const std::string_view text = tokens[token].text;
  if (text == "(") {
    OpenTypeParen(state, words);
  } else if (text == ")") {
    CloseTypeParen(state);
  } else if (text == "," && state.in_column_list && state.depth == 1) {
    state.word_in_definition = 0;
    state.constraint_definition = false;
  }
  if (text == "(" || text == ",") {
    state.after_add = false;
  }
  if (text == "::" && token + 1 < tokens.size()) {
    ApplyType(tokens, ReadType(tokens, words, words.OfToken(token + 1)), dropped);
  }
}

void RewriteTypeWord(TokenView& tokens, const Words& words, const RewriteScope& scope,
                     std::vector<bool>& dropped, TypeRewriteState& state, size_t& token) {
  const size_t word = words.OfToken(token);
  const std::string& lowered = words.text[word];
  if ((lowered == "cast" || lowered == "try_cast") && token + 1 < tokens.size() &&
      tokens[token + 1].text == "(") {
    state.cast_paren.resize(state.depth + 1, false);
    state.cast_paren[state.depth] = true;
  }
  if (state.in_column_list && state.depth == 1 && state.word_in_definition == 0 &&
      (lowered == "constraint" || lowered == "primary" || lowered == "unique" ||
       lowered == "check" || lowered == "foreign" || lowered == "like" || lowered == "exclude")) {
    state.constraint_definition = true;
  }
  const bool in_cast = state.depth < state.cast_paren.size() && state.cast_paren[state.depth];
  const bool filler =
      lowered == "column" || lowered == "if" || lowered == "not" || lowered == "exists";
  const bool definition_position =
      (state.in_column_list && state.depth == 1 && state.word_in_definition == 1 &&
       !state.constraint_definition) ||
      (state.after_add && state.add_words == 1 && !filler);
  const bool type_position =
      definition_position || state.after_type || (in_cast && lowered == "as");
  if (state.in_column_list && state.depth == 1) {
    state.word_in_definition++;
  }
  state.after_type = state.alters && lowered == "type";

  if (lowered == "add") {
    state.after_add = true;
    state.add_words = 0;
    return;
  }
  if (state.after_add && !filler) {
    if (state.add_words == 0 &&
        (lowered == "constraint" || lowered == "primary" || lowered == "foreign" ||
         lowered == "unique" || lowered == "check")) {
      state.after_add = false;
      return;
    }
    state.add_words++;
  }
  if (!type_position) {
    return;
  }
  if (definition_position && IsSerialType(lowered)) {
    if (scope.error != nullptr && scope.error->empty()) {
      *scope.error = SerialTypeError(lowered);
    }
    return;
  }
  const TypeSpan span = ReadType(tokens, words, word);
  if (span.found) {
    ApplyType(tokens, span, dropped);
    state.changed = true;
    if (span.end > token + 1) {
      token = span.end - 1;
    }
    if (state.in_column_list && state.depth == 1) {
      state.word_in_definition = 2;
    }
    return;
  }
  if (scope.domains != nullptr) {
    if (const std::optional<std::string> base = scope.domains->Find(scope.catalog, lowered)) {
      tokens.SetText(token, *base);
      state.changed = true;
    }
  }
}

void RewriteTypes(TokenView& tokens, const Words& words, const RewriteScope& scope,
                  std::vector<bool>& dropped, bool& changed) {
  TypeRewriteState state;
  state.alters = !words.text.empty() && words.text[0] == "alter";
  state.creates = !words.text.empty() && words.text[0] == "create";

  for (size_t token = 0; token < tokens.size(); token++) {
    if (!tokens[token].word) {
      RewriteTypeDelimiter(tokens, words, dropped, state, token);
      continue;
    }
    RewriteTypeWord(tokens, words, scope, dropped, state, token);
  }
  changed = changed || state.changed;
}

size_t NextSignificantToken(const TokenView& tokens, size_t index) {
  while (index < tokens.size() && !tokens[index].word && StartsWithSpace(tokens[index].text)) {
    index++;
  }
  return index;
}

bool IsWordAt(const TokenView& tokens, size_t index, std::string_view lower) {
  return index < tokens.size() && tokens[index].word && EqualFold(tokens[index].text, lower);
}

bool IsTextAt(const TokenView& tokens, size_t index, std::string_view text) {
  return index < tokens.size() && tokens[index].text == text;
}

void EraseTokens(TokenView& tokens, size_t first, size_t last) {
  for (size_t index = first; index <= last; index++) {
    tokens[index].text = {};
    tokens[index].word = false;
    tokens[index].folded.clear();
  }
}

size_t PgCatalogName(const TokenView& tokens, size_t first) {
  const size_t schema = NextSignificantToken(tokens, first);
  if (!IsWordAt(tokens, schema, "pg_catalog")) {
    return tokens.size();
  }
  const size_t dot = NextSignificantToken(tokens, schema + 1);
  if (!IsTextAt(tokens, dot, ".")) {
    return tokens.size();
  }
  const size_t name = NextSignificantToken(tokens, dot + 1);
  return name < tokens.size() ? name : tokens.size();
}

constexpr std::string_view kOperatorSymbols = "~!@#%^&|?=<>+-*/";

bool IsOperatorSymbol(std::string_view text) {
  if (text.empty()) {
    return false;
  }
  return std::ranges::all_of(text, [](char character) {
    return kOperatorSymbols.find(character) != std::string_view::npos;
  });
}

bool RewriteQualifiedOperators(TokenView& tokens) {
  bool changed = false;
  for (size_t index = 0; index < tokens.size(); index++) {
    if (!IsWordAt(tokens, index, "operator")) {
      continue;
    }
    const size_t open = NextSignificantToken(tokens, index + 1);
    if (!IsTextAt(tokens, open, "(")) {
      continue;
    }
    const size_t schema = NextSignificantToken(tokens, open + 1);
    if (!IsWordAt(tokens, schema, "pg_catalog")) {
      continue;
    }
    const size_t dot = NextSignificantToken(tokens, schema + 1);
    if (!IsTextAt(tokens, dot, ".")) {
      continue;
    }
    const size_t symbol = NextSignificantToken(tokens, dot + 1);
    if (symbol >= tokens.size() || tokens[symbol].word || !IsOperatorSymbol(tokens[symbol].text)) {
      continue;
    }
    const size_t close = NextSignificantToken(tokens, symbol + 1);
    if (!IsTextAt(tokens, close, ")")) {
      continue;
    }
    tokens[index].text = tokens[symbol].text;
    EraseTokens(tokens, index + 1, close);
    changed = true;
  }
  return changed;
}

enum class OidAliasType : std::uint8_t { Class, Proc, Type, Namespace };

struct OidAliasEntry {
  std::string_view name;
  OidAliasType type;
};

constexpr std::array<OidAliasEntry, 5> kOidAliasTypes = {{
    {"regclass", OidAliasType::Class},
    {"regproc", OidAliasType::Proc},
    {"regprocedure", OidAliasType::Proc},
    {"regtype", OidAliasType::Type},
    {"regnamespace", OidAliasType::Namespace},
}};

std::optional<OidAliasType> OidAliasTypeOf(std::string_view name) {
  const auto* const entry = std::ranges::find(kOidAliasTypes, name, &OidAliasEntry::name);
  return entry == kOidAliasTypes.end() ? std::nullopt : std::optional<OidAliasType>(entry->type);
}

std::string NameMatches(const char* column, const std::string& literal) {
  return std::string(column) + " = " + literal + " OR schema_name || '.' || " + column + " = " +
         literal;
}

std::string ObjectLookup(const char* table_function, const char* oid_column,
                         const char* name_column, const std::string& literal) {
  return "(SELECT " + std::string(oid_column) + " FROM " + table_function + "() WHERE " +
         NameMatches(name_column, literal) + " LIMIT 1)";
}

std::string TypeLookup(const std::string& literal) {
  const std::string pg_type_lookup =
      "(SELECT oid FROM pg_catalog.pg_type WHERE typname = " + literal +
      " OR 'pg_catalog.' || typname = " + literal + " LIMIT 1)";
  const std::string engine_name_lookup =
      "(SELECT map_to_pg_oid(canonical.type_name) FROM duckdb_types() AS alias "
      "JOIN (SELECT DISTINCT logical_type, type_name FROM duckdb_types() "
      "WHERE type_oid IS NOT NULL) AS canonical "
      "ON canonical.logical_type = alias.logical_type "
      "WHERE alias.type_name = " +
      literal + " AND map_to_pg_oid(canonical.type_name) IS NOT NULL LIMIT 1)";
  return "(SELECT COALESCE(" + pg_type_lookup + ", " + engine_name_lookup + "))";
}

std::optional<std::string> NumericOidAliasLiteral(std::string_view literal) {
  std::string text;
  if (!DecodeSqlLiteral(literal, SqlLiteralKind::kString, text)) {
    return std::nullopt;
  }
  uint32_t oid = 0;
  if (!ParseDecimalInteger<uint32_t>(text, oid)) {
    return std::nullopt;
  }
  return std::to_string(oid);
}

std::string OidAliasLookup(std::string_view literal, OidAliasType type) {
  if (const std::optional<std::string> oid = NumericOidAliasLiteral(literal); oid) {
    return "CAST(" + *oid + " AS BIGINT)";
  }
  const std::string name(literal);
  switch (type) {
    case OidAliasType::Proc:
      return ObjectLookup("duckdb_functions", "function_oid", "function_name", name);
    case OidAliasType::Type:
      return TypeLookup(name);
    case OidAliasType::Namespace:
      return "(SELECT oid FROM duckdb_schemas() WHERE schema_name = " + name + " LIMIT 1)";
    case OidAliasType::Class: {
      static constexpr std::array<std::pair<std::string_view, uint32_t>, 29> kCatalogOids = {{
          {"pg_am", 2601},          {"pg_attrdef", 2604},    {"pg_attribute", 1249},
          {"pg_cast", 2605},        {"pg_class", 1259},      {"pg_collation", 3456},
          {"pg_constraint", 2606},  {"pg_database", 1262},   {"pg_depend", 2608},
          {"pg_description", 2609}, {"pg_enum", 3501},       {"pg_extension", 3079},
          {"pg_index", 2610},       {"pg_inherits", 2611},   {"pg_namespace", 2615},
          {"pg_opclass", 2616},     {"pg_operator", 2617},   {"pg_policy", 3256},
          {"pg_proc", 1255},        {"pg_rewrite", 2618},    {"pg_roles", 12000},
          {"pg_sequence", 2224},    {"pg_settings", 12104},  {"pg_statistic_ext", 3381},
          {"pg_tables", 12033},     {"pg_tablespace", 1213}, {"pg_trigger", 2620},
          {"pg_type", 1247},        {"pg_views", 12028},
      }};
      std::string decoded_name;
      std::string_view catalog_name = name;
      if (DecodeSqlLiteral(literal, SqlLiteralKind::kString, decoded_name)) {
        catalog_name = decoded_name;
      }
      constexpr std::string_view prefix = "pg_catalog.";
      if (catalog_name.rfind(prefix, 0) == 0) {
        catalog_name.remove_prefix(prefix.size());
      }
      const auto found =
          std::find_if(kCatalogOids.begin(), kCatalogOids.end(),
                       [catalog_name](const auto& entry) { return entry.first == catalog_name; });
      if (found != kCatalogOids.end()) {
        return "CAST(" + std::to_string(found->second) + " AS BIGINT)";
      }
      const std::string catalog_lookup =
          "(SELECT catalog_class.oid FROM pg_catalog.pg_class AS catalog_class "
          "JOIN pg_catalog.pg_namespace AS catalog_namespace "
          "ON catalog_namespace.oid = catalog_class.relnamespace "
          "WHERE catalog_class.relname = " +
          name + " OR catalog_namespace.nspname || '.' || catalog_class.relname = " + name +
          " LIMIT 1)";
      return "(SELECT COALESCE(" + catalog_lookup + ", " +
             ObjectLookup("duckdb_tables", "table_oid", "table_name", name) + ", " +
             ObjectLookup("duckdb_views", "view_oid", "view_name", name) + ", " +
             ObjectLookup("duckdb_sequences", "sequence_oid", "sequence_name", name) + "))";
    }
  }
  return {};
}

size_t CastTargetType(const TokenView& tokens, size_t first) {
  const size_t colon = NextSignificantToken(tokens, first);
  if (!IsTextAt(tokens, colon, "::")) {
    return tokens.size();
  }
  const size_t target = NextSignificantToken(tokens, colon + 1);
  if (IsWordAt(tokens, target, "pg_catalog")) {
    const size_t name = PgCatalogName(tokens, target);
    return name < tokens.size() && tokens[name].word ? name : tokens.size();
  }
  return target < tokens.size() && tokens[target].word ? target : tokens.size();
}

bool RewriteRegistrationCasts(TokenView& tokens) {
  bool changed = false;
  for (size_t index = 0; index < tokens.size(); index++) {
    if (tokens[index].word || tokens[index].text.empty() || tokens[index].text[0] != '\'') {
      continue;
    }
    const size_t type = CastTargetType(tokens, index + 1);
    if (type >= tokens.size()) {
      continue;
    }
    const auto registration = OidAliasTypeOf(tokens[type].folded);
    if (!registration) {
      continue;
    }
    tokens.SetText(index, OidAliasLookup(tokens[index].text, *registration));
    EraseTokens(tokens, index + 1, type);
    changed = true;
  }
  for (size_t index = 0; index < tokens.size(); index++) {
    if (!IsWordAt(tokens, index, "cast")) {
      continue;
    }
    const size_t open = NextSignificantToken(tokens, index + 1);
    if (!IsTextAt(tokens, open, "(")) {
      continue;
    }
    const size_t close = tokens.PairOf(open);
    if (close == SqlTokens::kMissing || !IsTextAt(tokens, close, ")")) {
      continue;
    }
    size_t as_token = SqlTokens::kMissing;
    for (size_t position = open + 1; position < close; position++) {
      if (IsTextAt(tokens, position, "(")) {
        const size_t partner = tokens.PairOf(position);
        if (partner != SqlTokens::kMissing && partner < close) {
          position = partner;
          continue;
        }
      }
      if (IsWordAt(tokens, position, "as")) {
        as_token = position;
        break;
      }
    }
    if (as_token == SqlTokens::kMissing) {
      continue;
    }
    size_t type = NextSignificantToken(tokens, as_token + 1);
    if (IsWordAt(tokens, type, "pg_catalog")) {
      const size_t dot = NextSignificantToken(tokens, type + 1);
      if (IsTextAt(tokens, dot, ".")) {
        type = NextSignificantToken(tokens, dot + 1);
      }
    }
    if (type >= close) {
      continue;
    }
    const auto registration = OidAliasTypeOf(tokens[type].folded);
    if (!registration) {
      continue;
    }
    const char* function = *registration == OidAliasType::Class  ? "__hyleon_regclass"
                           : *registration == OidAliasType::Proc ? "__hyleon_regproc"
                           : *registration == OidAliasType::Type ? "__hyleon_regtype"
                                                                 : "__hyleon_regnamespace";
    tokens.SetText(index, hyleon::internal::HelperFunctionSql(function));
    EraseTokens(tokens, as_token, close - 1);
    changed = true;
  }
  return changed;
}

bool DropQualifiedDefaultCollation(TokenView& tokens) {
  bool changed = false;
  for (size_t index = 0; index < tokens.size(); index++) {
    if (!IsWordAt(tokens, index, "collate")) {
      continue;
    }
    const size_t name = PgCatalogName(tokens, index + 1);
    if (name >= tokens.size()) {
      continue;
    }
    const std::string& collation = tokens[name].folded;
    if (collation != "default" && collation != "\"default\"") {
      continue;
    }
    EraseTokens(tokens, index, name);
    changed = true;
  }
  return changed;
}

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
  if (!duckdb::HasPrefix(lowered, "use ")) {
    return std::nullopt;
  }
  const auto target = std::string_view(statement).substr(SkipSpace(statement, 4));
  const auto target_lower = FoldAscii(target);
  if (target_lower != "system" && target_lower != "system.pg_catalog" &&
      target_lower != "system.information_schema" && target_lower != "system.main") {
    return std::nullopt;
  }
  const std::string schema = target_lower == "system.information_schema" ? "information_schema"
                             : target_lower == "system.main"             ? "main"
                                                                         : "pg_catalog";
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

std::string RewritePostgresSql(std::string_view sql, RewriteScope scope,
                               SqlRewriteErrorOutlet failure) {
  CopySyntax syntax;
  CopyError error;
  ParseCopySyntax(sql, syntax, error);
  return RewritePostgresSql(sql, syntax, std::move(scope), failure);
}

std::string RewritePostgresSql(std::string_view sql, const CopySyntax& syntax, RewriteScope scope,
                               SqlRewriteErrorOutlet failure) {
  if (sql.empty()) {
    return std::string(sql);
  }
  if (const std::optional<std::string> isolation = RewriteShowTransactionIsolation(sql)) {
    return RewritePostgresSql(*isolation, std::move(scope), failure);
  }
  if (const std::optional<std::string> use_system = RewriteUseSystem(sql)) {
    return RewritePostgresSql(*use_system, std::move(scope), failure);
  }
  if (const std::optional<std::string> copy_header = RewriteFileCopyHeaderDefault(sql, syntax)) {
    return RewritePostgresSql(*copy_header, std::move(scope), failure);
  }
  const std::string explain_timing = RewriteExplainTiming(sql);
  const std::string_view explained_sql =
      explain_timing.empty() ? sql : std::string_view(explain_timing);
  SqlText stage(std::string(explained_sql), SqlBrackets::kParenthesesAndSquares);
  if (const auto offset = ExplainedSelectOffset(stage.tokens())) {
    return std::string(explained_sql.substr(0, *offset)) +
           RewritePostgresSql(explained_sql.substr(*offset), scope, failure);
  }
  SqlText json_stage = RewritePostgresJson(stage.sql(), stage.tokens(), failure);
  if (failure != nullptr && failure->has_value()) {
    return {};
  }
  if (!json_stage.empty()) {
    stage = std::move(json_stage);
  }
  SqlText numeric_stage = RewriteRoundedNumericDivision(stage.sql(), stage.tokens(), failure);
  if (!numeric_stage.empty()) {
    stage = std::move(numeric_stage);
  }
  const std::string_view rewritten_sql = stage.sql();
  TokenView tokens(rewritten_sql, stage.tokens());
  bool changed = RewriteQualifiedOperators(tokens);
  changed = DropQualifiedDefaultCollation(tokens) || changed;
  changed = RewriteRegistrationCasts(tokens) || changed;
  const Words words = CollectWords(tokens);

  std::vector<bool> dropped(tokens.size(), false);
  const bool settings_changed =
      RewriteSessionSettings(rewritten_sql, tokens, words, scope, dropped, failure);
  if (failure != nullptr && failure->has_value()) {
    return {};
  }
  const bool set_config_changed = RewriteSetConfigCalls(tokens, scope, dropped, failure);
  if (failure != nullptr && failure->has_value()) {
    return {};
  }
  const bool insert_changed = !words.text.empty() && words.text[0] == "insert" &&
                              TryRewriteOnConflict(tokens, words, scope, dropped);
  if (!words.text.empty() &&
      (StageDomainDefinition(tokens, words, scope) || StageDomainDrop(tokens, words, scope))) {
    return "SELECT 1";
  }
  if (words.text.empty() || (words.text[0] != "create" && words.text[0] != "alter")) {
    const bool any_change = changed || settings_changed || set_config_changed || insert_changed;
    return any_change ? Join(rewritten_sql, tokens, dropped) : std::string(rewritten_sql);
  }
  bool drop_at_commit = false;
  const bool on_commit = DropOnCommitClause(tokens, words, dropped, drop_at_commit);
  if (on_commit && !CreatesTemporaryTable(words)) {
    if (scope.error != nullptr && scope.error->empty()) {
      *scope.error = "ON COMMIT can only be used on temporary tables";
    }
    return std::string(rewritten_sql);
  }
  const bool like_rewritten = TryRewriteLikeClause(tokens, words, dropped);
  if (on_commit && scope.tables_at_commit != nullptr) {
    const std::string name = CreateTableName(tokens, words);
    if (!name.empty()) {
      scope.tables_at_commit->push_back(TempTableAtCommit{name, drop_at_commit});
    }
  }
  if (like_rewritten) {
    return Join(rewritten_sql, tokens, dropped);
  }

  DropIdentityClause(tokens, words, dropped);
  bool types_changed = settings_changed;
  for (const bool was_dropped : dropped) {
    types_changed = types_changed || was_dropped;
  }
  RewriteTypes(tokens, words, scope, dropped, types_changed);
  return changed || types_changed ? Join(rewritten_sql, tokens, dropped) : std::string(sql);
}

}
