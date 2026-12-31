#pragma once

#include "duckdb.hpp"

namespace hyleon::extension {

using namespace ::duckdb;

void RegisterLanceGrammar(DatabaseInstance& db);

}
