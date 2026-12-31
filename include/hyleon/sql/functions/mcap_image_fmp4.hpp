#pragma once

#include "duckdb/common/common.hpp"
namespace duckdb {
class ExtensionLoader;
}

namespace hyleon::sql {
using namespace ::duckdb;

void RegisterMcapImageFmp4Functions(ExtensionLoader& loader);

}
