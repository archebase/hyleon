#pragma once

#include "duckdb.hpp"
namespace duckdb {
class ExtensionLoader;
}

namespace duckdb::hyleon::extension::registration {

void RegisterExplain(ExtensionLoader& loader);

}
