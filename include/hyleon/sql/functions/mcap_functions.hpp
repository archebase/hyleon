namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::sql {
using namespace ::duckdb;

void RegisterMcapFunctions(ExtensionLoader& loader);

}
