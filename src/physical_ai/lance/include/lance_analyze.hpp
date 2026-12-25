#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

void RegisterHyleonAnalyzeStatements(ExtensionLoader& loader);
void InitializeHyleonAnalyzePlan();

}
