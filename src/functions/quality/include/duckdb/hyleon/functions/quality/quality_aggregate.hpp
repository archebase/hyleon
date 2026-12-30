namespace duckdb {
class ExtensionLoader;
}
#pragma once

namespace duckdb::hyleon::functions::quality {

void RegisterQualityAggregates(ExtensionLoader& loader);

}
