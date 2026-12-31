#pragma once

#include "duckdb/parser/parser_extension.hpp"

namespace hyleon::sql {

using duckdb::ParserExtension;
using duckdb::plan_function_t;

ParserExtension& StatementParserExtension(plan_function_t plan_function);

void InstallStatementParserExtension(ParserExtension& extension, plan_function_t plan_function);

}
