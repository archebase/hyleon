#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <duckdb/parser/simplified_token.hpp>

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

namespace hyleon::pgwire {

using hyleon::common::FoldAscii;
using hyleon::common::IsAsciiSpace;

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

inline bool StartsWithSpace(std::string_view text) {
  return !text.empty() && IsAsciiSpace(text.front());
}

inline bool EndsWithSpace(std::string_view text) {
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

inline Words CollectWords(const TokenView& tokens) {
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

inline size_t TypeArgumentsClose(const TokenView& tokens, size_t open) {
  const size_t close = tokens.PairOf(open);
  for (size_t argument = open + 1; close < tokens.size() && argument < close; argument++) {
    if (tokens[argument].word) {
      return SqlTokens::kMissing;
    }
  }
  return close;
}

inline std::string_view EngineTypeName(std::string_view name) {
  const auto* const alias = std::ranges::find(kTypeAliases, name, &TypeAlias::name);
  return alias == kTypeAliases.end() ? std::string_view{} : alias->engine;
}

inline bool IsSerialType(std::string_view name) {
  return name == "serial" || name == "bigserial" || name == "smallserial";
}

inline std::string SerialTypeError(std::string_view name) {
  return "column type \"" + std::string(name) +
         "\" is not supported: create the sequence with CREATE SEQUENCE, then declare the column "
         "with DEFAULT nextval('<sequence>')";
}

inline TypeSpan ReadType(const TokenView& tokens, const Words& words, size_t first) {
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

inline bool IsTypeTerminator(std::string_view word) {
  return word == "not" || word == "null" || word == "default" || word == "check" ||
         word == "collate" || word == "constraint" || word == "primary" || word == "unique" ||
         word == "references" || word == "generated";
}

inline TypeSpan ReadWrittenType(const TokenView& tokens, const Words& words, size_t first) {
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

inline void DropIdentityClause(const TokenView& tokens, const Words& words,
                               std::vector<bool>& dropped) {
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

inline std::string Join(std::string_view sql, const TokenView& tokens,
                        const std::vector<bool>& dropped) {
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

inline void ApplyType(TokenView& tokens, const TypeSpan& span, std::vector<bool>& dropped) {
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

}
