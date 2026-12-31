namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace hyleon::extension {

using namespace ::duckdb;

void RegisterQuality(ExtensionLoader& loader);

}
