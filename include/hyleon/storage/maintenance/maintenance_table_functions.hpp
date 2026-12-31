#pragma once

#include "duckdb/function/table_function.hpp"

namespace hyleon::storage {

using duckdb::TableFunction;

TableFunction LanceInternalCompactTableFunction();
TableFunction LanceInternalCleanupTableFunction();

}
