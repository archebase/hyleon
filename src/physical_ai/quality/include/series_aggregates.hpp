#pragma once

namespace duckdb {

class ExtensionLoader;

void RegisterSeriesAggregates(ExtensionLoader& loader);

}
