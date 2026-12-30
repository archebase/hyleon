#include "detail/numeric_compat.hpp"
#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <duckdb/parser/simplified_token.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon/common/failure/errors.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {
namespace {

constexpr std::array<const char*, 11> kOperandBoundaries = {
    "select", "from", "where", "when", "then", "else", "as", "in", "and", "or", "by",
};

constexpr std::array<const char*, 22> kTypeNames = {
    "numeric",   "decimal",     "bigint",   "integer", "smallint", "int",     "int2", "int4",
    "int8",      "real",        "boolean",  "bool",    "text",     "varchar", "date", "time",
    "timestamp", "timestamptz", "interval", "uuid",    "json",     "jsonb",
};

constexpr size_t kNumericCastNestingLimit = 1024;

constexpr std::string_view kCastNestingLimitExceeded =
    "bare numeric cast nesting exceeds the compatibility limit";

void ReportCastNestingLimit(SqlRewriteErrorOutlet failure) {
  ReportRewriteFailure(failure, std::string(kCastNestingLimitExceeded),
                       std::string(sqlstate::kProgramLimitExceeded));
}

using CastOperandBudget = size_t;

std::optional<size_t> CastOperand(const SqlTokens& tokens, size_t end, CastOperandBudget& budget,
                                  SqlRewriteErrorOutlet failure);

bool IsBoundary(const SqlTokens& tokens, size_t position) {
  return std::ranges::any_of(kOperandBoundaries,
                             [&](const char* word) { return tokens.Word(position, word); });
}

bool IsConstant(const SqlTokens& tokens, size_t position) {
  const auto type = tokens.items[position].type;
  return type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_NUMERIC_CONSTANT ||
         type == duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT;
}

std::optional<size_t> MatchCaseEnd(const SqlTokens& tokens, size_t start) {
  int depth = 1;
  while (start > 0 && depth > 0) {
    start--;
    if (tokens.Word(start, "end")) {
      depth++;
    }
    if (tokens.Word(start, "case")) {
      depth--;
    }
  }
  if (depth != 0) {
    return std::nullopt;
  }
  return start;
}

std::optional<size_t> MatchBracket(const SqlTokens& tokens, size_t start, CastOperandBudget& budget,
                                   SqlRewriteErrorOutlet failure) {
  const bool index = tokens.Text(start, "]");
  start = tokens.PairAt(start);
  if (start == SqlTokens::kMissing) {
    return std::nullopt;
  }
  if (index) {
    return CastOperand(tokens, start, budget, failure);
  }
  if (start > 0 && (tokens.Word(start - 1, "filter") || tokens.Word(start - 1, "over"))) {
    return CastOperand(tokens, start - 1, budget, failure);
  }
  if (start > 0 && tokens.Name(start - 1) && !IsBoundary(tokens, start - 1)) {
    start--;
  }
  return start;
}

size_t MatchQualifiedName(const SqlTokens& tokens, size_t start) {
  while (start >= 2 && tokens.Text(start - 1, ".") && tokens.Name(start - 2)) {
    start -= 2;
  }
  return start;
}

size_t MatchDollarParameter(const SqlTokens& tokens, size_t start) {
  if (start > 0 && tokens.Text(start - 1, "$") &&
      tokens.items[start - 1].end == tokens.items[start].begin &&
      (tokens.Name(start) || IsConstant(tokens, start))) {
    return start - 1;
  }
  return start;
}

size_t MatchCastTypeName(const SqlTokens& tokens, size_t start) {
  if (start == 0 ||
      tokens.items[start].type != duckdb::SimplifiedTokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT) {
    return start;
  }
  for (const char* const type : kTypeNames) {
    if (tokens.Word(start - 1, type)) {
      return start - 1;
    }
  }
  return start;
}

std::optional<size_t> CastOperand(const SqlTokens& tokens, size_t end, CastOperandBudget& budget,
                                  SqlRewriteErrorOutlet failure) {
  while (end > 0) {
    if (++budget > kNumericCastNestingLimit) {
      ReportCastNestingLimit(failure);
      return std::nullopt;
    }
    size_t start = end - 1;
    if (tokens.Word(start, "end")) {
      const auto case_begin = MatchCaseEnd(tokens, start);
      if (!case_begin) {
        return std::nullopt;
      }
      start = *case_begin;
    } else if (tokens.Text(start, ")") || tokens.Text(start, "]")) {
      const auto bracket_begin = MatchBracket(tokens, start, budget, failure);
      if (!bracket_begin) {
        return std::nullopt;
      }
      start = *bracket_begin;
    } else if (!tokens.Name(start) && !IsConstant(tokens, start)) {
      return std::nullopt;
    }
    start = MatchQualifiedName(tokens, start);
    start = MatchDollarParameter(tokens, start);
    start = MatchCastTypeName(tokens, start);
    if (start > 0 && tokens.Text(start - 1, "::")) {
      end = start - 1;
      continue;
    }
    return start;
  }
  return std::nullopt;
}

struct CastMatch {
  size_t begin = 0;
  size_t finish = 0;
  size_t inside_begin = 0;
  size_t inside_end = 0;
};

bool Failed(SqlRewriteErrorOutlet failure) {
  return failure != nullptr && failure->has_value();
}

std::optional<CastMatch> MatchCastAt(const SqlTokens& tokens, size_t first, size_t last,
                                     size_t index, SqlRewriteErrorOutlet failure) {
  std::optional<CastMatch> match;
  if (tokens.Word(index, "cast") && index + 1 < tokens.items.size() &&
      tokens.Text(index + 1, "(") && tokens.PairAt(index + 1) != SqlTokens::kMissing) {
    const size_t finish = tokens.PairAt(index + 1);
    if (finish < index + 5 || !tokens.Word(finish - 2, "as") ||
        !(tokens.Word(finish - 1, "numeric") || tokens.Word(finish - 1, "decimal"))) {
      return std::nullopt;
    }
    match = CastMatch{index, finish, index + 2, finish - 2};
  } else if (index > first && tokens.Text(index - 1, "::") &&
             (tokens.Word(index, "numeric") || tokens.Word(index, "decimal"))) {
    if (index + 1 < tokens.items.size() &&
        (tokens.Text(index + 1, "(") || tokens.Text(index + 1, "["))) {
      return std::nullopt;
    }
    CastOperandBudget budget = 0;
    const auto begin = CastOperand(tokens, index - 1, budget, failure);
    if (Failed(failure)) {
      return std::nullopt;
    }
    if (!begin || *begin < first) {
      return std::nullopt;
    }
    match = CastMatch{*begin, index, *begin, index - 1};
  } else {
    return std::nullopt;
  }
  if (match->inside_end <= match->inside_begin || match->finish >= last) {
    return std::nullopt;
  }
  return match;
}

bool PreferCastMatch(const CastMatch& candidate, const CastMatch& current) {
  return candidate.begin < current.begin ||
         (candidate.begin == current.begin && candidate.finish > current.finish);
}

std::optional<CastMatch> FindCastMatch(const SqlTokens& tokens, size_t first, size_t last,
                                       SqlRewriteErrorOutlet failure) {
  std::optional<CastMatch> best;
  for (size_t i = first; i < last; i++) {
    const std::optional<CastMatch> candidate = MatchCastAt(tokens, first, last, i, failure);
    if (Failed(failure)) {
      return std::nullopt;
    }
    if (!candidate) {
      continue;
    }
    if (!best || PreferCastMatch(*candidate, *best)) {
      best = candidate;
    }
  }
  return best;
}

void RenderCastRange(const SqlTokens& tokens, std::string_view sql, size_t first, size_t last,
                     size_t depth, std::string& out, SqlRewriteErrorOutlet failure);

void RenderCastMatch(const SqlTokens& tokens, std::string_view sql, const CastMatch& match,
                     size_t depth, std::string& out, SqlRewriteErrorOutlet failure) {
  if (depth >= kNumericCastNestingLimit) {
    ReportCastNestingLimit(failure);
    return;
  }
  std::string inner;
  RenderCastRange(tokens, sql, match.inside_begin, match.inside_end, depth + 1, inner, failure);
  if (Failed(failure)) {
    return;
  }
  out += ReplacePreservingComments(
      tokens, {tokens.items[match.begin].begin, tokens.items[match.finish].end},
      {SqlRange{match.inside_begin, match.inside_end}},
      std::string("(" + ::hyleon::common::detail::HelperFunctionSql("__hyleon_numeric") + "(")
          .append(inner)
          .append("))"));
}

void RenderCastRange(const SqlTokens& tokens, std::string_view sql, size_t first, size_t last,
                     size_t depth, std::string& out, SqlRewriteErrorOutlet failure) {
  if (first >= last || Failed(failure)) {
    return;
  }
  constexpr size_t kNoMatch = SqlTokens::kMissing;
  const size_t span = last - first;
  std::vector<CastMatch> matches;
  std::vector<size_t> at_begin(span, kNoMatch);
  for (size_t i = first; i < last; i++) {
    const std::optional<CastMatch> candidate = MatchCastAt(tokens, first, last, i, failure);
    if (Failed(failure)) {
      return;
    }
    if (!candidate) {
      continue;
    }
    const size_t at = candidate->begin - first;
    if (at_begin[at] == kNoMatch || candidate->finish > matches[at_begin[at]].finish) {
      at_begin[at] = matches.size();
    }
    matches.push_back(*candidate);
  }
  std::vector<size_t> best_from(span, kNoMatch);
  size_t best = kNoMatch;
  for (size_t at = span; at-- > 0;) {
    if (at_begin[at] != kNoMatch) {
      best = at_begin[at];
    }
    best_from[at] = best;
  }
  size_t cursor = first;
  while (cursor < last) {
    const size_t index = best_from[cursor - first];
    if (index == kNoMatch) {
      out.append(sql.substr(tokens.items[cursor].begin,
                            tokens.items[last - 1].end - tokens.items[cursor].begin));
      return;
    }
    const CastMatch& match = matches[index];
    if (match.begin > cursor) {
      out.append(sql.substr(tokens.items[cursor].begin,
                            tokens.items[match.begin - 1].end - tokens.items[cursor].begin));
    }
    RenderCastMatch(tokens, sql, match, depth, out, failure);
    if (Failed(failure)) {
      return;
    }
    cursor = match.finish + 1;
  }
}
}

std::optional<std::string> RewriteBareNumericCasts(std::string_view sql, const SqlTokens& tokens,
                                                   SqlRewriteErrorOutlet failure) {
  if (!tokens.balanced || tokens.items.empty()) {
    return std::nullopt;
  }
  const std::optional<CastMatch> match = FindCastMatch(tokens, 0, tokens.items.size(), failure);
  if (Failed(failure) || !match) {
    return std::nullopt;
  }
  std::string out;
  out.reserve(sql.size() + (tokens.items.size() * 4));
  RenderCastRange(tokens, sql, 0, tokens.items.size(), 0, out, failure);
  if (Failed(failure)) {
    return std::nullopt;
  }
  return out;
}

}
