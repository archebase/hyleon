#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hyleon::pgwire {

struct FragmentCacheMetricRow {
  std::string metric;
  std::string kind;
  double value = 0.0;
  std::string details;
};

void RecordFragmentsCacheHit(std::uint64_t count = 1);
void RecordFragmentsCacheRefresh(std::uint64_t count = 1);
void RecordFragmentsCacheRefreshSeconds(double seconds);
void RecordFragmentsJsonBytes(std::uint64_t bytes);
void RecordFragmentsVersionMismatch(std::uint64_t count = 1);
void RecordOptimizeFragmentsSelected(std::uint64_t count = 1);

void ResetFragmentCacheMetrics();
std::vector<FragmentCacheMetricRow> FragmentCacheMetricsSnapshot();

}
