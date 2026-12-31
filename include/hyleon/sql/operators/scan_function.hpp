#pragma once

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::TableFunction;

struct LanceScanBindData;

// Builds the table function exposed by LanceTableEntry::GetScanFunction.
TableFunction LanceTableScanFunction();

// Loads the Arrow schema for a bound Lance scan dataset into bind.
void LanceLoadScanSchema(ClientContext& context, LanceScanBindData& bind);

}  // namespace hyleon::sql
