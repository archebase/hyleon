#pragma once

#include "duckdb.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

void RegisterLanceJsonArrow(DBConfig& config);

}
