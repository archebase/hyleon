#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

namespace hyleon::storage {

using duckdb::ExtensionLoader;

void RegisterLanceIndexListFunctions(ExtensionLoader& loader);

}
