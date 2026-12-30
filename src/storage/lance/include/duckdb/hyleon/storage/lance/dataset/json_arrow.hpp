#pragma once

#include "duckdb.hpp"

namespace duckdb::hyleon::storage::lance::dataset {

void RegisterLanceJsonArrow(DBConfig& config);

}
