#pragma once

#include "duckdb.hpp"

namespace hyleon::storage {

using duckdb::DBConfig;

void RegisterLanceJsonArrow(DBConfig& config);

}
