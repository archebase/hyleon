namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace duckdb::hyleon::functions::mcap {

void RegisterMcapCopy(ExtensionLoader& loader);

}
