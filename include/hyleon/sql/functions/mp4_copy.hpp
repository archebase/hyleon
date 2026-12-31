namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::sql {

using duckdb::ExtensionLoader;

void RegisterMp4Copy(ExtensionLoader& loader);

}
