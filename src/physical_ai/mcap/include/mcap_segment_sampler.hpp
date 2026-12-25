#pragma once

namespace duckdb {

class ExtensionLoader;

namespace physical_ai {

void RegisterMcapSegmentFunctions(ExtensionLoader& loader);

}
}
