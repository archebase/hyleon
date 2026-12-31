#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

void RegisterLanceIndexListFunctions(ExtensionLoader& loader);

}
