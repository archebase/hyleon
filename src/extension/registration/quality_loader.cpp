#include "quality_loader.hpp"

#include "duckdb/hyleon/functions/quality/quality_aggregate.hpp"
#include "duckdb/hyleon/functions/quality/series_aggregates.hpp"
#include "duckdb/hyleon/functions/quality/video_probe.hpp"

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::functions::quality {}
using namespace duckdb::hyleon::functions::quality;

namespace duckdb::hyleon::extension::registration {

void RegisterQuality(ExtensionLoader& loader) {
  RegisterQualityAggregates(loader);
  RegisterSeriesAggregates(loader);
  RegisterVideoProbe(loader);
}

}
