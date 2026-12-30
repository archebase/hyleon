#include "detail/display_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "duckdb/hyleon/storage/lance/catalog/display_cache.hpp"
#include "duckdb/logging/logger.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/catalog_display.hpp"

using namespace ::duckdb::hyleon::storage::lance::catalog::detail;
using namespace ::hyleon::common::json;

namespace hyleon::pgwire {

std::string SerializeFragmentsJson(const std::vector<FragmentDisplay>& fragments) {
  std::string json = "[";
  for (size_t index = 0; index < fragments.size(); index++) {
    if (index > 0) {
      json.push_back(',');
    }
    const auto& fragment = fragments[index];
    const auto optional_count = [](int64_t count) {
      return count < 0 ? std::string("null") : std::to_string(count);
    };
    bool first = true;
    std::string row = "{";
    ::hyleon::common::json::JsonAppendObjectField(row, first, "fragment_id", fragment.fragment_id);
    ::hyleon::common::json::JsonAppendObjectField(row, first, "num_rows",
                                                  optional_count(fragment.num_rows));
    ::hyleon::common::json::JsonAppendObjectField(row, first, "disk_bytes",
                                                  optional_count(fragment.disk_bytes));
    row.push_back('}');
    json += row;
  }
  json.push_back(']');
  return json;
}

}  // namespace hyleon::pgwire

namespace duckdb::hyleon::storage::lance::catalog {

FragmentCacheWriteResult WriteFragmentCacheWithCas(
    duckdb::ClientContext& context, ::hyleon::metadata::MetadataStore& store, int64_t table_id,
    int64_t expected_fragments_version, const std::string& fragments_json,
    int64_t fragments_version, const std::vector<FragmentDisplay>& fragments) {
  FragmentCacheWriteResult result;
  result.fragments = fragments;
  result.json = fragments_json;
  int64_t expected = expected_fragments_version;
  for (int attempt = 0; attempt < 3; attempt++) {
    result.attempts = attempt + 1;
    const auto written =
        store.UpdateTableCatalogFragments(table_id, fragments_json, fragments_version, expected);
    if (written == ::hyleon::metadata::WriteResult::Changed) {
      result.outcome = FragmentCacheWriteOutcome::Changed;
      return result;
    }
    if (written == ::hyleon::metadata::WriteResult::NotFound) {
      result.outcome = FragmentCacheWriteOutcome::NotFound;
      DUCKDB_LOG_WARNING(context,
                         "hyleon: fragments cache table %lld disappeared while writing manifest "
                         "version %lld; returning manifest fragments",
                         static_cast<long long>(table_id),
                         static_cast<long long>(fragments_version));
      return result;
    }
    ::hyleon::metadata::TableInfo refreshed;
    if (!store.GetTableById(table_id, refreshed) || refreshed.deleted) {
      result.outcome = FragmentCacheWriteOutcome::NotFound;
      DUCKDB_LOG_WARNING(context,
                         "hyleon: fragments cache table %lld disappeared while writing manifest "
                         "version %lld; returning manifest fragments",
                         static_cast<long long>(table_id),
                         static_cast<long long>(fragments_version));
      return result;
    }
    if (refreshed.fragments_version == fragments_version &&
        !refreshed.catalog_fragments_json.empty()) {
      result.outcome = FragmentCacheWriteOutcome::CacheHit;
      result.json = refreshed.catalog_fragments_json;
      result.fragments = ParseFragmentsJson(refreshed.catalog_fragments_json);
      DUCKDB_LOG_WARNING(context,
                         "hyleon: fragments cache write conflicted for table %lld; using cached "
                         "manifest version %lld after %d attempt(s)",
                         static_cast<long long>(table_id),
                         static_cast<long long>(fragments_version), result.attempts);
      return result;
    }
    expected = refreshed.fragments_version;
  }
  result.outcome = FragmentCacheWriteOutcome::Conflict;
  DUCKDB_LOG_WARNING(context,
                     "hyleon: fragments cache write conflicted for table %lld after %d attempt(s); "
                     "returning manifest fragments for version %lld",
                     static_cast<long long>(table_id), result.attempts,
                     static_cast<long long>(fragments_version));
  return result;
}

}  // namespace duckdb::hyleon::storage::lance::catalog
