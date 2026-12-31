namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::sql {
using namespace ::duckdb;

void RegisterLerobotCopy(ExtensionLoader& loader);
void RegisterZarrCopy(ExtensionLoader& loader);

}
