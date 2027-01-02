#include "common/detail/internal_names.hpp"
#include "hyleon/pgwire/pg_compat.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <duckdb/parser/simplified_token.hpp>

#include "../detail/compat_rewrite_internal.hpp"
#include "../detail/compat_sql_tokens.hpp"
#include "../detail/explain_compat.hpp"
#include "../detail/json_compat.hpp"
#include "../detail/numeric_compat.hpp"
#include "../detail/pg_catalog_oids.hpp"
#include "../detail/sql_escapes.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

namespace hyleon::pgwire {
namespace {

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
  if (!DecodeSqlLiteral(literal, SqlLiteralKind::String, text)) {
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
      std::string decoded_name;
      std::string_view catalog_name = name;
      if (DecodeSqlLiteral(literal, SqlLiteralKind::String, decoded_name)) {
        catalog_name = decoded_name;
      }
      constexpr std::string_view prefix = "pg_catalog.";
      if (catalog_name.starts_with(prefix)) {
        catalog_name.remove_prefix(prefix.size());
      }
      if (const std::optional<uint32_t> oid = PgCatalogOid(catalog_name); oid) {
        return "CAST(" + std::to_string(*oid) + " AS BIGINT)";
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
    const char* function = "__hyleon_regnamespace";
    if (*registration == OidAliasType::Class) {
      function = "__hyleon_regclass";
    } else if (*registration == OidAliasType::Proc) {
      function = "__hyleon_regproc";
    } else if (*registration == OidAliasType::Type) {
      function = "__hyleon_regtype";
    }
    tokens.SetText(index, ::hyleon::common::HelperFunctionSql(function));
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

bool JsonBuildObjectRewrite(TokenView& tokens) {
  bool changed = false;
  for (size_t index = 0; index < tokens.size(); index++) {
    if (!IsWordAt(tokens, index, "json_build_object")) {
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
    size_t previous = tokens.size();
    for (size_t cursor = index; cursor > 0;) {
      cursor--;
      if (!tokens[cursor].text.empty() &&
          (tokens[cursor].word || !StartsWithSpace(tokens[cursor].text))) {
        previous = cursor;
        break;
      }
    }
    if (previous < tokens.size() && tokens[previous].word &&
        (EqualFold(tokens[previous].text, "function") ||
         EqualFold(tokens[previous].text, "macro"))) {
      continue;
    }
    if (previous < tokens.size() && IsTextAt(tokens, previous, ".")) {
      size_t schema = tokens.size();
      for (size_t cursor = previous; cursor > 0;) {
        cursor--;
        if (!tokens[cursor].text.empty() &&
            (tokens[cursor].word || !StartsWithSpace(tokens[cursor].text))) {
          schema = cursor;
          break;
        }
      }
      if (schema < tokens.size() && tokens[schema].word) {
        EraseTokens(tokens, schema, previous);
      }
    }
    tokens.SetText(index, "json_object");
    std::vector<std::pair<size_t, size_t>> arguments;
    size_t argument_first = SqlTokens::kMissing;
    size_t argument_last = SqlTokens::kMissing;
    const auto finish_argument = [&]() {
      if (argument_first != SqlTokens::kMissing) {
        arguments.emplace_back(argument_first, argument_last);
        argument_first = SqlTokens::kMissing;
        argument_last = SqlTokens::kMissing;
      }
    };
    for (size_t position = open + 1; position < close; position++) {
      const std::string_view text = tokens[position].text;
      if (text.empty() || StartsWithSpace(text) || text.starts_with("--") ||
          text.starts_with("/*")) {
        continue;
      }
      if (IsTextAt(tokens, position, ",")) {
        finish_argument();
        continue;
      }
      if (IsTextAt(tokens, position, "(") || IsTextAt(tokens, position, "[")) {
        const size_t partner = tokens.PairOf(position);
        if (partner != SqlTokens::kMissing && partner < close) {
          if (argument_first == SqlTokens::kMissing) {
            argument_first = position;
          }
          argument_last = partner;
          position = partner;
          continue;
        }
      }
      if (argument_first == SqlTokens::kMissing) {
        argument_first = position;
      }
      argument_last = position;
    }
    finish_argument();
    for (size_t argument = 0; argument < arguments.size(); argument += 2) {
      const auto [first, last] = arguments[argument];
      const std::string first_text(tokens[first].text);
      if (first == last) {
        tokens.SetText(first, "CAST(" + first_text + " AS VARCHAR)");
      } else {
        const std::string last_text(tokens[last].text);
        tokens.SetText(first, "CAST((" + first_text);
        tokens.SetText(last, last_text + ") AS VARCHAR)");
      }
    }
    changed = true;
  }
  return changed;
}

}  // namespace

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
  SqlText stage(std::string(explained_sql), SqlBrackets::ParenthesesAndSquares);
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
  changed = JsonBuildObjectRewrite(tokens) || changed;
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

}  // namespace hyleon::pgwire
