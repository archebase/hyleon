#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {

class ExtensionLoader;

namespace physical_ai {

void RegisterMcapFamilyFunctions(ExtensionLoader& loader);

}
}