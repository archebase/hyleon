#include "pgwire/fragment_cache_metrics.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "json_support.hpp"

namespace hyleon::pgwire {

namespace {

struct FragmentCacheMetricsState {
  std::uint64_t cache_hit = 0;
  std::uint64_t cache_refresh = 0;
  double refresh_seconds_sum = 0.0;
  std::uint64_t refresh_seconds_count = 0;
  double refresh_seconds_max = 0.0;
  std::uint64_t json_bytes_last = 0;
  std::uint64_t json_bytes_max = 0;
  std::uint64_t version_mismatch = 0;
  std::uint64_t optimize_fragments_selected = 0;
};

std::mutex& MetricsMutex() {
  static std::mutex mutex;
  return mutex;
}

FragmentCacheMetricsState& MetricsState() {
  static FragmentCacheMetricsState state;
  return state;
}

FragmentCacheMetricRow CounterRow(const char* metric, std::uint64_t value) {
  FragmentCacheMetricRow row;
  row.metric = metric;
  row.kind = "counter";
  row.value = static_cast<double>(value);
  row.details = "{}";
  return row;
}

}

void RecordFragmentsCacheHit(std::uint64_t count) {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  MetricsState().cache_hit += count;
}

void RecordFragmentsCacheRefresh(std::uint64_t count) {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  MetricsState().cache_refresh += count;
}

void RecordFragmentsCacheRefreshSeconds(double seconds) {
  const double observed = seconds < 0.0 ? 0.0 : seconds;
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  auto& state = MetricsState();
  state.refresh_seconds_sum += observed;
  state.refresh_seconds_count++;
  if (observed > state.refresh_seconds_max) {
    state.refresh_seconds_max = observed;
  }
}

void RecordFragmentsJsonBytes(std::uint64_t bytes) {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  auto& state = MetricsState();
  state.json_bytes_last = bytes;
  if (bytes > state.json_bytes_max) {
    state.json_bytes_max = bytes;
  }
}

void RecordFragmentsVersionMismatch(std::uint64_t count) {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  MetricsState().version_mismatch += count;
}

void RecordOptimizeFragmentsSelected(std::uint64_t count) {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  MetricsState().optimize_fragments_selected += count;
}

void ResetFragmentCacheMetrics() {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  MetricsState() = FragmentCacheMetricsState{};
}

std::vector<FragmentCacheMetricRow> FragmentCacheMetricsSnapshot() {
  const std::lock_guard<std::mutex> guard(MetricsMutex());
  const auto& state = MetricsState();
  std::vector<FragmentCacheMetricRow> rows;
  rows.reserve(6);
  rows.push_back(CounterRow("fragments_cache_hit", state.cache_hit));
  rows.push_back(CounterRow("fragments_cache_refresh", state.cache_refresh));
  FragmentCacheMetricRow refresh_seconds;
  refresh_seconds.metric = "fragments_cache_refresh_seconds";
  refresh_seconds.kind = "histogram";
  refresh_seconds.value = state.refresh_seconds_sum;
  refresh_seconds.details = duckdb::physical_ai::JsonObjectElements(
      {{"count", std::to_string(state.refresh_seconds_count)},
       {"max", duckdb::physical_ai::JsonDouble(state.refresh_seconds_max)}});
  rows.push_back(std::move(refresh_seconds));
  FragmentCacheMetricRow json_bytes;
  json_bytes.metric = "fragments_json_bytes";
  json_bytes.kind = "gauge";
  json_bytes.value = static_cast<double>(state.json_bytes_last);
  json_bytes.details =
      duckdb::physical_ai::JsonObjectElements({{"last", std::to_string(state.json_bytes_last)},
                                               {"max", std::to_string(state.json_bytes_max)}});
  rows.push_back(std::move(json_bytes));
  rows.push_back(CounterRow("fragments_version_mismatch", state.version_mismatch));
  rows.push_back(CounterRow("optimize_fragments_selected", state.optimize_fragments_selected));
  return rows;
}

}
