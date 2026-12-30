#pragma once

#include <vector>

#include "duckdb/parser/grammar_change.hpp"

namespace duckdb::hyleon::auth {

std::vector<GrammarChange> HyleonRoleGrammarChanges();

}
