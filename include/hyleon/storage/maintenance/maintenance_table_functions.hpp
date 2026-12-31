#pragma once

#include "duckdb/function/table_function.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

TableFunction LanceInternalCompactTableFunction();
TableFunction LanceInternalCleanupTableFunction();

}
