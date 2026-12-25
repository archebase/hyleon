#include "quality_loader.hpp"

#include "quality_aggregate.hpp"
#include "series_aggregates.hpp"
#include "video_probe.hpp"

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

void LoadQuality(ExtensionLoader& loader) {
  RegisterQualityAggregates(loader);
  RegisterSeriesAggregates(loader);
  RegisterVideoProbe(loader);
}

}
