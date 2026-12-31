#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

void InitializeHyleonAnalyzePlan();

}
