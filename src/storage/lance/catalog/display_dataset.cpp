#include "detail/display_helpers.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "detail/display_internal.hpp"
#include "duckdb/hyleon/storage/lance/catalog/display_cache.hpp"
#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/pgwire/catalog_display.hpp"
#include "yyjson.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/logging/logger.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/metadata/metadata_store.hpp"
using namespace duckdb::hyleon::storage::lance;
using namespace duckdb::hyleon::storage::lance::catalog;
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace duckdb::hyleon::storage::lance::catalog::detail {

std::string MeasureDatasetVersion(void* dataset) {
  const int64_t version = lance_dataset_version(dataset);
  if (version < 0) {
    return {};
  }
  return ::hyleon::common::text::LanceSnapshotId(version);
}

DatasetMeasurement MeasureDataset(duckdb::ClientContext& context, const std::string& location) {
  DatasetMeasurement measurement;
  if (location.empty()) {
    return measurement;
  }
  duckdb::hyleon::storage::lance::RegisterLanceLocationCredentials(context, location);
  const ::duckdb::hyleon::storage::lance::LanceDatasetHandle handle =
      ::duckdb::hyleon::storage::lance::LanceOpenPathDataset(context, location);
  if (!handle) {
    return measurement;
  }
  const bool mem_wal_enabled =
      duckdb::hyleon::storage::lance::LanceDatasetMemWalEnabled(handle.Handle());
  measurement.row_count = mem_wal_enabled ? lance_dataset_mem_wal_count_rows(handle.Handle())
                                          : lance_dataset_count_rows(handle.Handle());
  measurement.dataset_version = MeasureDatasetVersion(handle.Handle());
  size_t fragment_count = 0;
  auto* fragments = lance_dataset_list_fragment_stats(handle.Handle(), &fragment_count);
  if (fragments != nullptr) {
    measurement.fragments = static_cast<int64_t>(fragment_count);
    int64_t bytes = 0;
    bool complete = true;
    for (const auto& fragment : std::span(fragments, fragment_count)) {
      if (fragment.disk_bytes_complete == 0) {
        complete = false;
        continue;
      }
      bytes += static_cast<int64_t>(fragment.disk_bytes);
    }
    if (mem_wal_enabled) {
      measurement.fragments = lance_dataset_mem_wal_fragment_count(handle.Handle());
      const auto mem_wal_bytes = lance_dataset_mem_wal_live_bytes(handle.Handle());
      if (mem_wal_bytes > 0) {
        bytes += mem_wal_bytes;
      }
    }
    measurement.bytes = complete ? bytes : -1;
    lance_free_fragment_stats_list(fragments, fragment_count);
  }
  measurement.available = true;
  return measurement;
}

int64_t LocationTotalBytes(duckdb::ClientContext& context, const std::string& catalog_location,
                           const std::string& entry) {
  return duckdb::hyleon::storage::lance::LanceLocationTotalSize(
      context, duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
                   catalog_location, entry));
}

int64_t LocationFileBytes(duckdb::ClientContext& context, const std::string& catalog_location,
                          const std::string& entry) {
  const auto path = duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
      catalog_location, entry);
  return duckdb::NumericCast<int64_t>(duckdb::hyleon::storage::lance::LanceObjectSize(
      duckdb::hyleon::storage::lance::ResolveLanceObjectLocation(context, path)));
}

int64_t MeasureReclaimableAt(duckdb::ClientContext& context, const std::string& location) {
  const auto measurement = MeasureDataset(context, location);
  if (!measurement.available || measurement.bytes < 0) {
    return -1;
  }
  const auto total = duckdb::hyleon::storage::lance::LanceLocationTotalSize(context, location);
  const auto data_total = LocationTotalBytes(context, location, "data");
  const auto index_total = LocationTotalBytes(context, location, "_indices");
  const auto transaction_total = LocationTotalBytes(context, location, "_transactions");
  const auto deletion_total = LocationTotalBytes(context, location, "_deletions");
  const auto versions_total = LocationTotalBytes(context, location, "_versions");
  int64_t active_versions = versions_total;
  const auto version = detail::DatasetVersionNumber(measurement.dataset_version);
  if (version.has_value()) {
    const auto manifest = "_versions/" +
                          std::to_string(std::numeric_limits<uint64_t>::max() - *version) +
                          ".manifest";
    active_versions = LocationFileBytes(context, location, manifest) +
                      LocationFileBytes(context, location, "_versions/latest_version_hint.json");
  }
  int64_t active_transactions = transaction_total;
  if (version.has_value()) {
    active_transactions = 0;
    for (const auto& entry : duckdb::hyleon::storage::lance::ListLanceLocation(
             context, duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
                          location, "_transactions"))) {
      if (entry.is_directory) {
        continue;
      }
      const auto read_version = detail::TransactionReadVersion(entry.name);
      if (read_version.has_value() && !detail::TransactionStillActive(*read_version, *version)) {
        continue;
      }
      active_transactions += LocationFileBytes(context, location, "_transactions/" + entry.name);
    }
  }
  const auto other =
      total - data_total - index_total - transaction_total - deletion_total - versions_total;
  const auto active = measurement.bytes + index_total + active_transactions + deletion_total +
                      active_versions + std::max<int64_t>(other, 0);
  return std::max<int64_t>(0, total - active);
}

std::optional<double> JSONReal(duckdb_yyjson::yyjson_val* value) {
  if (value == nullptr || !duckdb_yyjson::yyjson_is_num(value)) {
    return std::nullopt;
  }
  return duckdb_yyjson::yyjson_get_num(value);
}

std::optional<::hyleon::common::json::JSONDocument> ParseJSONArray(const std::string& json) {
  if (json.empty()) {
    return std::nullopt;
  }
  duckdb_yyjson::yyjson_read_err error{};
  auto document =
      ::hyleon::common::json::JSONDocument::Parse(json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  if (!::hyleon::common::json::JSONIsArray(document.Root())) {
    return std::nullopt;
  }
  return document;
}

std::vector<ParsedColumnStatistics> ParseColumnStatistics(const std::string& json) {
  auto document = ParseJSONArray(json);
  if (!document) {
    return {};
  }
  const auto rows = ::hyleon::common::json::TryReadJSONItems<ParsedColumnStatistics>(
      document->Root(),
      [](duckdb_yyjson::yyjson_val* item) -> std::optional<ParsedColumnStatistics> {
        if (!::hyleon::common::json::JSONIsObject(item)) {
          return std::nullopt;
        }
        ParsedColumnStatistics row;
        row.name = ::hyleon::common::json::TryReadJSONString(
                       ::hyleon::common::json::JSONField(item, "name"))
                       .value_or(std::string());
        row.null_count = ::hyleon::common::json::TryReadJSONInt64(
            ::hyleon::common::json::JSONField(item, "null_count"));
        row.distinct_count = JSONReal(::hyleon::common::json::JSONField(item, "distinct_count"));
        row.minimum = ::hyleon::common::json::TryReadJSONString(
            ::hyleon::common::json::JSONField(item, "min"));
        row.maximum = ::hyleon::common::json::TryReadJSONString(
            ::hyleon::common::json::JSONField(item, "max"));
        return row;
      });
  return rows ? *rows : std::vector<ParsedColumnStatistics>{};
}

std::vector<std::string> ParseColumnsJson(const std::string& json) {
  auto document = ParseJSONArray(json);
  if (document) {
    const auto columns = ::hyleon::common::json::TryReadJSONItems<std::string>(
        document->Root(), [](duckdb_yyjson::yyjson_val* item) {
          return ::hyleon::common::json::TryReadJSONString(item);
        });
    return columns ? *columns : std::vector<std::string>{};
  }
  std::vector<std::string> columns;
  if (!json.empty() && json.front() != '[') {
    std::string current;
    for (const char character : json) {
      if (character == ',') {
        if (!current.empty()) {
          columns.push_back(std::move(current));
          current.clear();
        }
      } else {
        current.push_back(character);
      }
    }
    if (!current.empty()) {
      columns.push_back(std::move(current));
    }
  }
  return columns;
}

std::vector<FragmentDisplay> ParseFragmentsJson(const std::string& json) {
  auto document = ParseJSONArray(json);
  if (!document) {
    return {};
  }
  const auto rows = ::hyleon::common::json::TryReadJSONItems<FragmentDisplay>(
      document->Root(), [](duckdb_yyjson::yyjson_val* item) -> std::optional<FragmentDisplay> {
        if (!::hyleon::common::json::JSONIsObject(item)) {
          return std::nullopt;
        }
        FragmentDisplay row;
        ::hyleon::common::json::ForEachJSONObjectField(item, [&](std::string_view field,
                                                                 duckdb_yyjson::yyjson_val* value) {
          if (field == "fragment_id") {
            row.fragment_id =
                ::hyleon::common::json::TryReadJSONInt64(value).value_or(row.fragment_id);
          } else if (field == "num_rows") {
            row.num_rows = ::hyleon::common::json::TryReadJSONInt64(value).value_or(row.num_rows);
          } else if (field == "disk_bytes") {
            row.disk_bytes =
                ::hyleon::common::json::TryReadJSONInt64(value).value_or(row.disk_bytes);
          }
        });
        return row;
      });
  return rows ? *rows : std::vector<FragmentDisplay>{};
}

std::optional<std::vector<FragmentDisplay>> LoadFragments(duckdb::ClientContext& context,
                                                          ::hyleon::metadata::MetadataStore& store,
                                                          const ResolvedTable& table,
                                                          std::string* out_json) {
  if (table.location.empty()) {
    return std::nullopt;
  }
  duckdb::hyleon::storage::lance::RegisterLanceLocationCredentials(context, table.location);
  const int64_t latest =
      duckdb::hyleon::storage::lance::LanceDatasetLatestVersion(context, table.location);
  if (latest >= 0 && latest == table.fragments_version && !table.fragments_json.empty()) {
    DUCKDB_LOG_DEBUG(context, "hyleon: fragments cache hit for table %lld at manifest version %lld",
                     static_cast<long long>(table.table_id),
                     static_cast<long long>(table.fragments_version));
    if (out_json != nullptr) {
      *out_json = table.fragments_json;
    }
    return ParseFragmentsJson(table.fragments_json);
  }
  if (latest >= 0 && latest != table.fragments_version) {
    DUCKDB_LOG_INFO(context,
                    "hyleon: fragments cache version mismatch for table %lld: cached=%lld "
                    "manifest=%lld",
                    static_cast<long long>(table.table_id),
                    static_cast<long long>(table.fragments_version),
                    static_cast<long long>(latest));
  }
  const auto rebuild_started = std::chrono::steady_clock::now();
  const ::duckdb::hyleon::storage::lance::LanceDatasetHandle handle =
      ::duckdb::hyleon::storage::lance::LanceOpenPathDataset(context, table.location);
  if (!handle) {
    throw duckdb::IOException("Cannot read the fragments of the Lance dataset %s%s", table.location,
                              duckdb::hyleon::storage::lance::LanceFormatErrorSuffix());
  }
  int64_t dataset_version = lance_dataset_version(handle.Handle());
  if (dataset_version < 0) {
    dataset_version = latest;
  }
  size_t fragment_count = 0;
  auto* fragments = lance_dataset_list_fragment_stats(handle.Handle(), &fragment_count);
  if (fragments == nullptr) {
    throw duckdb::IOException("Cannot read the fragments of the Lance dataset %s%s", table.location,
                              duckdb::hyleon::storage::lance::LanceFormatErrorSuffix());
  }
  std::vector<FragmentDisplay> rows;
  rows.reserve(fragment_count);
  for (const auto& fragment : std::span(fragments, fragment_count)) {
    FragmentDisplay row;
    row.fragment_id = static_cast<int64_t>(fragment.fragment_id);
    row.num_rows = fragment.num_rows < 0 ? -1 : static_cast<int64_t>(fragment.num_rows);
    row.disk_bytes =
        fragment.disk_bytes_complete == 0 ? -1 : static_cast<int64_t>(fragment.disk_bytes);
    rows.push_back(row);
  }
  lance_free_fragment_stats_list(fragments, fragment_count);
  const std::string json = SerializeFragmentsJson(rows);
  const double rebuild_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - rebuild_started).count();
  DUCKDB_LOG_INFO(context,
                  "hyleon: fragments cache rebuilt for table %lld at manifest version %lld: "
                  "fragments=%zu json_bytes=%zu rebuild_ms=%.3f",
                  static_cast<long long>(table.table_id), static_cast<long long>(dataset_version),
                  rows.size(), json.size(), rebuild_seconds * 1000.0);
  if (out_json != nullptr) {
    *out_json = json;
  }
  if (!table.read_only && dataset_version >= 0) {
    const auto write = WriteFragmentCacheWithCas(
        context, store, table.table_id, table.fragments_version, json, dataset_version, rows);
    if (write.outcome == FragmentCacheWriteOutcome::CacheHit) {
      if (out_json != nullptr) {
        *out_json = write.json;
      }
      return write.fragments;
    }
    if (write.outcome == FragmentCacheWriteOutcome::Conflict) {
      return write.fragments;
    }
    if (write.outcome == FragmentCacheWriteOutcome::NotFound) {
      return write.fragments;
    }
  }
  return rows;
}

int64_t CurrentStatisticsRowCount(::hyleon::metadata::MetadataStore& store, int64_t table_id,
                                  const std::string& dataset_version) {
  if (dataset_version.empty()) {
    return -1;
  }
  for (const auto& statistics : store.ListStatistics(table_id)) {
    if (statistics.snapshot_id == dataset_version) {
      return statistics.row_count;
    }
  }
  return -1;
}

}  // namespace duckdb::hyleon::storage::lance::catalog::detail
