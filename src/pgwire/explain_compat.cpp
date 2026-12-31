#include "detail/explain_compat.hpp"

#include <cstddef>
#include <optional>

#include "hyleon/pgwire/sql_tokens.hpp"

namespace hyleon::pgwire {

std::optional<size_t> ExplainedSelectOffset(const SqlTokens& tokens) {
  if (tokens.items.empty() || !tokens.Word(0, "explain")) {
    return std::nullopt;
  }
  size_t query = 1;
  if (tokens.Text(query, "(")) {
    const size_t close = tokens.CloseOf(query);
    if (close >= tokens.items.size()) {
      return std::nullopt;
    }
    query = close + 1;
  } else {
    while (query < tokens.items.size() &&
           (tokens.Word(query, "analyze") || tokens.Word(query, "verbose"))) {
      query++;
    }
  }
  if (!IsSingleSelectSql(tokens, query)) {
    return std::nullopt;
  }
  return tokens.items[query].begin;
}

}
