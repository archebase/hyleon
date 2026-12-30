#pragma once

#include "duckdb/parser/parser_extension.hpp"

namespace duckdb::hyleon::extension {

ParserExtension& StatementParserExtension(plan_function_t plan_function);

void InstallStatementParserExtension(ParserExtension& extension, plan_function_t plan_function);

}
