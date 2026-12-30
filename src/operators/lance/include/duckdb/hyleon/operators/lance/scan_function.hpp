#pragma once

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"

namespace duckdb::hyleon::operators::lance {

struct LanceScanBindData;

// Builds the table function exposed by LanceTableEntry::GetScanFunction.
TableFunction LanceTableScanFunction();

// Loads the Arrow schema for a bound Lance scan dataset into bind.
void LanceLoadScanSchema(ClientContext& context, LanceScanBindData& bind);

}  // namespace duckdb::hyleon::operators::lance
