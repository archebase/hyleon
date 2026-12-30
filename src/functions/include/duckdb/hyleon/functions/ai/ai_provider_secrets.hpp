#pragma once

#include "duckdb.hpp"

namespace duckdb::hyleon::functions::ai {

void RegisterAIProviderSecrets(DatabaseInstance& instance);

}
