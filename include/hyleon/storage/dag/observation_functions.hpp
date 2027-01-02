#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

namespace hyleon::storage {

void RegisterDagObservationFunctions(duckdb::ExtensionLoader& loader);

}  // namespace hyleon::storage
