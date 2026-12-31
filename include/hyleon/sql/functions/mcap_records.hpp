#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {
class ExtensionLoader;
}

namespace hyleon::sql {

using duckdb::ExtensionLoader;

void RegisterMcapRecordFunctions(ExtensionLoader& loader);

}
