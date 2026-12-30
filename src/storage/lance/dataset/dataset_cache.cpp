#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"

#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"

#include "duckdb/common/types/hash.hpp"

#include <cstdint>
#include <utility>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::dataset {

LanceDatasetCacheEntry::LanceDatasetCacheEntry(LanceDatasetHandle dataset_p, string display_uri_p)
    : dataset(std::move(dataset_p)) {
  dataset.SetDisplayUri(std::move(display_uri_p));
}

LanceDatasetCacheEntry::~LanceDatasetCacheEntry() = default;

namespace {

void AppendCacheKeyPart(string& key, const string& value) {
  key += to_string(value.size());
  key += ':';
  key += value;
  key += ';';
}

void AppendCacheKeyPart(string& key, idx_t value) {
  AppendCacheKeyPart(key, to_string(value));
}

string FingerprintCacheKeyPart(const string& value) {
  return to_string(Hash(value.c_str(), value.size()));
}

shared_ptr<LanceDatasetCacheEntry> AdoptOpenedDataset(LanceDatasetHandle dataset,
                                                      string display_uri, bool* out_cache_hit) {
  if (out_cache_hit != nullptr) {
    *out_cache_hit = false;
  }
  if (!dataset) {
    return {};
  }
  return make_shared_ptr<LanceDatasetCacheEntry>(std::move(dataset), std::move(display_uri));
}

string LanceBuildDirNamespaceDatasetCacheKey(const LanceNamespaceTableConfig& cfg) {
  return LanceBuildResolvedPathDatasetCacheKey(LanceDirectoryNamespaceDatasetUri(cfg),
                                               cfg.option_keys, cfg.option_values);
}

}

string LanceBuildResolvedPathDatasetCacheKey(const string& open_path,
                                             const vector<string>& option_keys,
                                             const vector<string>& option_values) {
  if (option_keys.size() != option_values.size()) {
    throw InternalException("Storage option keys/values size mismatch for Lance dataset cache");
  }

  string key = "path|";
  AppendCacheKeyPart(key, open_path);
  AppendCacheKeyPart(key, option_keys.size());
  for (idx_t i = 0; i < option_keys.size(); i++) {
    AppendCacheKeyPart(key, option_keys[i]);
    AppendCacheKeyPart(key, option_values[i]);
  }
  return key;
}

string LanceBuildPathDatasetCacheKey(ClientContext& context, const string& path) {
  const LanceResolvedStorageOptions resolved(context, path);
  return LanceBuildResolvedPathDatasetCacheKey(resolved.OpenPath(), resolved.Keys(),
                                               resolved.Values());
}

string LanceBuildNamespaceDatasetCacheKey(const LanceNamespaceDatasetCacheKeyInput& input) {
  string key = "namespace|";
  AppendCacheKeyPart(key, input.endpoint);
  AppendCacheKeyPart(key, input.table_id);
  AppendCacheKeyPart(key, FingerprintCacheKeyPart(input.bearer_token));
  AppendCacheKeyPart(key, FingerprintCacheKeyPart(input.api_key));
  AppendCacheKeyPart(key, input.delimiter);
  AppendCacheKeyPart(key, FingerprintCacheKeyPart(input.headers_tsv));
  return key;
}

shared_ptr<LanceDatasetCacheEntry> LanceGetOrOpenDatasetEntry(ClientContext& context,
                                                              const string& path,
                                                              bool* out_cache_hit) {
  auto dataset = LanceOpenPathDataset(context, path);
  return AdoptOpenedDataset(std::move(dataset), path, out_cache_hit);
}

shared_ptr<LanceDatasetCacheEntry> LanceGetOrOpenDatasetEntryInNamespace(
    ClientContext& context, const LanceNamespaceTarget& target, const string& table_id,
    string& out_display_uri, bool* out_cache_hit) {
  string table_uri;
  auto dataset = LanceOpenDatasetInNamespace(context, target, table_id, table_uri);
  if (!dataset) {
    out_display_uri.clear();
    if (out_cache_hit != nullptr) {
      *out_cache_hit = false;
    }
    return {};
  }
  out_display_uri = table_uri.empty() ? target.endpoint + "/" + table_id : std::move(table_uri);
  return AdoptOpenedDataset(std::move(dataset), out_display_uri, out_cache_hit);
}

shared_ptr<LanceDatasetCacheEntry> LanceGetOrOpenDatasetEntryForTable(ClientContext& context,
                                                                      const LanceTableEntry& table,
                                                                      string& out_display_uri,
                                                                      bool* out_cache_hit) {
  out_display_uri = table.DatasetUri();
  if (table.IsUnreadableDataset()) {
    throw IOException(UnreadableLanceDatasetError(table.name.GetIdentifierName(),
                                                  table.UnreadableDatasetError()));
  }
  if (!table.IsNamespaceBacked()) {
    const int64_t visible_version = LanceResolveTableSnapshotVersion(context, table);
    if (visible_version > 0) {
      const LanceResolvedStorageOptions resolved(context, table.DatasetUri());
      vector<string> option_keys = resolved.Keys();
      vector<string> option_values = resolved.Values();
      LanceAppendTableSnapshotOptions(context, table, option_keys, option_values);
      auto dataset =
          LanceOpenResolvedDataset(context, resolved.OpenPath(), option_keys, option_values);
      out_display_uri = table.DatasetUri();
      return AdoptOpenedDataset(std::move(dataset), out_display_uri, out_cache_hit);
    }
    return LanceGetOrOpenDatasetEntry(context, table.DatasetUri(), out_cache_hit);
  }

  const auto& cfg = table.NamespaceConfig();
  if (cfg.IsDirectory()) {
    string table_uri;
    auto dataset = LanceOpenDatasetInDirNamespace(context, cfg.root, cfg.table_id, cfg.option_keys,
                                                  cfg.option_values, table_uri);
    if (!dataset) {
      out_display_uri.clear();
      if (out_cache_hit != nullptr) {
        *out_cache_hit = false;
      }
      return {};
    }
    auto display_uri = !table_uri.empty() ? LanceNormalizeS3Scheme(table_uri)
                                          : LanceDirectoryNamespaceDatasetUri(cfg);
    out_display_uri = display_uri;
    return AdoptOpenedDataset(std::move(dataset), std::move(display_uri), out_cache_hit);
  }

  const LanceNamespaceTarget target = ResolveLanceNamespaceTarget(context, cfg.endpoint_options);
  return LanceGetOrOpenDatasetEntryInNamespace(context, target, cfg.table_id, out_display_uri,
                                               out_cache_hit);
}

string LanceBuildDatasetCacheKeyForTable(ClientContext& context, const LanceTableEntry& table) {
  if (!table.IsNamespaceBacked()) {
    return LanceBuildPathDatasetCacheKey(context, table.DatasetUri());
  }

  const auto& cfg = table.NamespaceConfig();
  if (cfg.IsDirectory()) {
    return LanceBuildDirNamespaceDatasetCacheKey(cfg);
  }

  const LanceNamespaceTarget target = ResolveLanceNamespaceTarget(context, cfg.endpoint_options);
  LanceNamespaceDatasetCacheKeyInput const cache_key_input{target.endpoint,     cfg.table_id,
                                                           target.bearer_token, target.api_key,
                                                           target.delimiter,    target.headers_tsv};
  return LanceBuildNamespaceDatasetCacheKey(cache_key_input);
}

void LanceInvalidateDatasetCache([[maybe_unused]] ClientContext& context,
                                 [[maybe_unused]] const string& cache_key) {}

void LanceInvalidateDatasetCacheForPath([[maybe_unused]] ClientContext& context,
                                        const string& path) {
  if (!path.empty()) {
    (void)lance_read_caches_invalidate(path.c_str());
  }
}

void LanceInvalidateDatasetCacheForTable(ClientContext& context, const LanceTableEntry& table) {
  LanceInvalidateDatasetCacheForPath(context, table.DatasetUri());
}

}
