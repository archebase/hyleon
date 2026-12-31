#pragma once

#include "duckdb.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

void RegisterAIProviderSecrets(DatabaseInstance& instance);

}
