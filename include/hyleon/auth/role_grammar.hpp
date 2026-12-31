#pragma once

#include <vector>

#include "duckdb/parser/grammar_change.hpp"

namespace hyleon::auth {
using namespace ::duckdb;

std::vector<GrammarChange> HyleonRoleGrammarChanges();

}
