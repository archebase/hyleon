#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "compat_sql_tokens.hpp"
#include "hyleon/pgwire/pg_compat.hpp"

namespace hyleon::pgwire {

namespace detail {

bool TryRewriteLikeClause(TokenView& tokens, const Words& words, std::vector<bool>& dropped);

bool DropOnCommitClause(const TokenView& tokens, const Words& words, std::vector<bool>& dropped,
                        bool& drop);

bool CreatesTemporaryTable(const Words& words);

std::string CreateTableName(const TokenView& tokens, const Words& words);

bool TryRewriteOnConflict(TokenView& tokens, const Words& words, const RewriteScope& scope,
                          std::vector<bool>& dropped);

bool RewriteSessionSettings(std::string_view rewritten_sql, TokenView& tokens, const Words& words,
                            const RewriteScope& scope, std::vector<bool>& dropped,
                            SqlRewriteErrorOutlet failure);

bool RewriteSetConfigCalls(TokenView& tokens, const RewriteScope& scope, std::vector<bool>& dropped,
                           SqlRewriteErrorOutlet failure);

std::string RewriteExplainTiming(std::string_view sql);

}

std::optional<std::string> RewriteUseSystem(std::string_view sql);

std::optional<std::string> RewriteShowTransactionIsolation(std::string_view sql);

}
