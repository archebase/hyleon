#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {

class ExtensionLoader;

namespace physical_ai {

void RegisterMcapImageFmp4Functions(ExtensionLoader& loader);

}
}