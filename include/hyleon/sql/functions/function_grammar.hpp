#pragma once

#include <vector>

#include "duckdb/parser/grammar_change.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

std::vector<GrammarChange> HyleonFunctionGrammarChanges();

}
