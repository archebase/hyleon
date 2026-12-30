#pragma once

#include "duckdb/common/common.hpp"
namespace duckdb {
class ExtensionLoader;
}

namespace duckdb::hyleon::functions::mcap {

void RegisterMcapImageFmp4Functions(ExtensionLoader& loader);

}
