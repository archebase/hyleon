#pragma once

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::TableFunction;

struct LanceScanBindData;

TableFunction LanceTableScanFunction();

void LanceLoadScanSchema(ClientContext& context, LanceScanBindData& bind);

}  // namespace hyleon::sql
