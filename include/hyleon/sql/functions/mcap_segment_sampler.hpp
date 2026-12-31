namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::sql {
using namespace ::duckdb;

void RegisterMcapSegmentFunctions(ExtensionLoader& loader);

}
