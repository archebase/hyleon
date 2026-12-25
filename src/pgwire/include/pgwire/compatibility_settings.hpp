#pragma once

#include "duckdb.hpp"

namespace hyleon::pgwire {

void RegisterCompatibilitySettings(duckdb::DBConfig& config);

}
