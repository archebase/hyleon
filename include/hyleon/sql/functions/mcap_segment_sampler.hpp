namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::sql {

using duckdb::ExtensionLoader;

void RegisterMcapSegmentFunctions(ExtensionLoader& loader);

}
