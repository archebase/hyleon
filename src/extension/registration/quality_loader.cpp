#include "quality_loader.hpp"

#include "hyleon/sql/functions/quality_aggregate.hpp"
#include "hyleon/sql/functions/series_aggregates.hpp"
#include "hyleon/sql/functions/video_probe.hpp"

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
using namespace ::duckdb;
namespace hyleon::sql {}
using namespace hyleon::sql;

namespace hyleon::extension {

void RegisterQuality(ExtensionLoader& loader) {
  RegisterQualityAggregates(loader);
  RegisterSeriesAggregates(loader);
  RegisterVideoProbe(loader);
}

}
