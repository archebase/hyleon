#pragma once

#include "duckdb.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb::hyleon::auth {

void RegisterAuthFunctions(duckdb::ExtensionLoader& loader);
void RegisterAuthPlannerExtension(duckdb::DatabaseInstance& db);

}
