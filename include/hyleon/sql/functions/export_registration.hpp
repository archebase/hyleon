namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::sql {

using duckdb::ExtensionLoader;

void RegisterLerobotCopy(ExtensionLoader& loader);
void RegisterZarrCopy(ExtensionLoader& loader);

}
