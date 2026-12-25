#pragma once

namespace duckdb {

class ExtensionLoader;

namespace physical_ai {

void RegisterMcapBlobFunctions(ExtensionLoader& loader);

}
}