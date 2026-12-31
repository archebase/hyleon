#pragma once

#include "duckdb.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace hyleon::auth {
using namespace ::duckdb;

void RegisterAuthFunctions(duckdb::ExtensionLoader& loader);
void RegisterAuthPlannerExtension(duckdb::DatabaseInstance& db);

}
