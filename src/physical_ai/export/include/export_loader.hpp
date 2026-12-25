#pragma once

namespace duckdb {

class ExtensionLoader;

void LoadExport(ExtensionLoader& loader);

namespace physical_ai {

void LoadLerobotCopy(ExtensionLoader& loader);
void LoadZarrCopy(ExtensionLoader& loader);

}
}
