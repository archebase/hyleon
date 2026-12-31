#pragma once

#include <vector>

#include "duckdb/parser/grammar_change.hpp"

namespace hyleon::sql {

using duckdb::GrammarChange;

std::vector<GrammarChange> HyleonFunctionGrammarChanges();

}
