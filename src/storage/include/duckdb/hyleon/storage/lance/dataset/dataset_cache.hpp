#pragma once

#include "duckdb.hpp"

#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
namespace duckdb::hyleon::storage::lance::catalog {
class LanceTableEntry;
}
using ::duckdb::hyleon::storage::lance::catalog::LanceTableEntry;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::dataset {

struct LanceNamespaceDatasetCacheKeyInput {
  string endpoint;
  string table_id;
  string bearer_token;
  string api_key;
  string delimiter;
  string headers_tsv;
};

class LanceDatasetCacheEntry {
public:
  LanceDatasetCacheEntry(LanceDatasetHandle dataset_p, string display_uri_p);
  ~LanceDatasetCacheEntry();

  LanceDatasetCacheEntry(const LanceDatasetCacheEntry&) = delete;
  LanceDatasetCacheEntry& operator=(const LanceDatasetCacheEntry&) = delete;
  LanceDatasetCacheEntry(LanceDatasetCacheEntry&&) = delete;
  LanceDatasetCacheEntry& operator=(LanceDatasetCacheEntry&&) = delete;

  [[nodiscard]] void* Handle() const {
    return dataset.Handle();
  }
  [[nodiscard]] const string& DisplayUri() const {
    return dataset.DisplayUri();
  }

private:
  LanceDatasetHandle dataset;
};

shared_ptr<LanceDatasetCacheEntry> LanceGetOrOpenDatasetEntry(ClientContext& context,
                                                              const string& path,
                                                              bool* out_cache_hit = nullptr);

string LanceBuildResolvedPathDatasetCacheKey(const string& open_path,
                                             const vector<string>& option_keys,
                                             const vector<string>& option_values);

string LanceBuildPathDatasetCacheKey(ClientContext& context, const string& path);

string LanceBuildNamespaceDatasetCacheKey(const LanceNamespaceDatasetCacheKeyInput& input);

string LanceBuildDatasetCacheKeyForTable(ClientContext& context, const LanceTableEntry& table);

shared_ptr<LanceDatasetCacheEntry> LanceGetOrOpenDatasetEntryInNamespace(
    ClientContext& context, const LanceNamespaceTarget& target, const string& table_id,
    string& out_display_uri, bool* out_cache_hit = nullptr);

shared_ptr<LanceDatasetCacheEntry> LanceGetOrOpenDatasetEntryForTable(
    ClientContext& context, const LanceTableEntry& table, string& out_display_uri,
    bool* out_cache_hit = nullptr);

void LanceInvalidateDatasetCache(ClientContext& context, const string& cache_key);
void LanceInvalidateDatasetCacheForPath(ClientContext& context, const string& path);
void LanceInvalidateDatasetCacheForTable(ClientContext& context, const LanceTableEntry& table);

}
