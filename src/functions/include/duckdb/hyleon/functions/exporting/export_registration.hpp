namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace duckdb::hyleon::functions::exporting {

void RegisterLerobotCopy(ExtensionLoader& loader);
void RegisterZarrCopy(ExtensionLoader& loader);

}
