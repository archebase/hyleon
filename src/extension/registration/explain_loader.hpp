#pragma once

#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
}

namespace hyleon::extension {

using namespace ::duckdb;

void RegisterExplain(ExtensionLoader& loader);

}
