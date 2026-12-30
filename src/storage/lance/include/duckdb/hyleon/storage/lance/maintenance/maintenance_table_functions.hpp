#pragma once

#include "duckdb/function/table_function.hpp"

namespace duckdb::hyleon::storage::lance::maintenance {

TableFunction LanceInternalCompactTableFunction();
TableFunction LanceInternalCleanupTableFunction();

}
