namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace duckdb::hyleon::functions::mcap {

void RegisterMcapSegmentFunctions(ExtensionLoader& loader);

}
