#pragma once

#include "duckdb.hpp"

namespace hyleon::sql {

using duckdb::DatabaseInstance;

void RegisterAIProviderSecrets(DatabaseInstance& instance);

}
