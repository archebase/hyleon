#pragma once

#include <vector>

#include "duckdb/parser/grammar_change.hpp"

namespace duckdb::hyleon::functions::library {

std::vector<GrammarChange> HyleonFunctionGrammarChanges();

}
