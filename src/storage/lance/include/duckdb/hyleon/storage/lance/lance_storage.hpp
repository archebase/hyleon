#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"

namespace duckdb::hyleon::storage::lance::catalog {
class LanceTableEntry;
struct LanceNamespaceTableConfig;
}

namespace duckdb::hyleon::storage::lance {

using ::duckdb::hyleon::storage::lance::catalog::LanceNamespaceTableConfig;
using ::duckdb::hyleon::storage::lance::catalog::LanceTableEntry;

string LanceNormalizeS3Scheme(const string& path);
string LanceNormalizeObjectOpenScheme(const string& path);

string LanceS3Bucket(const string& location);
string LanceEndpointWithBucket(const string& endpoint, const string& bucket);
string LanceEndpointWithoutBucket(const string& endpoint, const string& bucket);

void RegisterLanceDeploymentCredentials(ClientContext& context, const string& catalog_name,
                                        const string& location);

struct LanceObjectLocation {
  string uri;
  vector<string> keys;
  vector<string> values;

  [[nodiscard]] string Identity() const;
};

LanceObjectLocation ResolveLanceObjectLocation(ClientContext& context, const string& path);

string ReadLanceObject(const LanceObjectLocation& location);
string ReadLanceObjectRange(const LanceObjectLocation& location, uint64_t offset, uint64_t length);

uint64_t LanceObjectSize(const LanceObjectLocation& location);

void BuildStorageOptionPointerArrays(const vector<string>& option_keys,
                                     const vector<string>& option_values,
                                     vector<const char*>& out_key_ptrs,
                                     vector<const char*>& out_value_ptrs);

class LanceStorageOptionPointers {
public:
  LanceStorageOptionPointers() = default;
  LanceStorageOptionPointers(const vector<string>& option_keys,
                             const vector<string>& option_values) {
    BuildStorageOptionPointerArrays(option_keys, option_values, key_ptrs_, value_ptrs_);
  }

  const char** Keys() {
    return key_ptrs_.empty() ? nullptr : key_ptrs_.data();
  }
  const char** Values() {
    return value_ptrs_.empty() ? nullptr : value_ptrs_.data();
  }
  [[nodiscard]] idx_t Count() const {
    return key_ptrs_.size();
  }

private:
  vector<const char*> key_ptrs_;
  vector<const char*> value_ptrs_;
};

class LanceNamespaceAuthPointers {
public:
  LanceNamespaceAuthPointers(const string& bearer_token, const string& api_key,
                             const string& delimiter, const string& headers_tsv)
      : bearer_token_(bearer_token.empty() ? nullptr : bearer_token.c_str()),
        api_key_(api_key.empty() ? nullptr : api_key.c_str()),
        delimiter_(delimiter.empty() ? nullptr : delimiter.c_str()),
        headers_tsv_(headers_tsv.empty() ? nullptr : headers_tsv.c_str()) {}

  [[nodiscard]] const char* BearerToken() const {
    return bearer_token_;
  }
  [[nodiscard]] const char* ApiKey() const {
    return api_key_;
  }
  [[nodiscard]] const char* Delimiter() const {
    return delimiter_;
  }
  [[nodiscard]] const char* HeadersTsv() const {
    return headers_tsv_;
  }

private:
  const char* bearer_token_;
  const char* api_key_;
  const char* delimiter_;
  const char* headers_tsv_;
};

static constexpr uint64_t kLanceDefaultMaxRowsPerFile = 1024ULL * 1024ULL;
static constexpr uint64_t kLanceDefaultMaxRowsPerGroup = 1024ULL;
static constexpr uint64_t kLanceDefaultMaxBytesPerFile = 512ULL * 1024ULL * 1024ULL;

void ResolveLanceNamespaceAuth(ClientContext& context, const string& endpoint,
                               const unordered_map<string, Value>& options,
                               string& out_bearer_token, string& out_api_key);
void ResolveLanceNamespaceAuth(ClientContext& context, const string& endpoint,
                               const named_argument_map_t& options, string& out_bearer_token,
                               string& out_api_key);
void ResolveLanceNamespaceAuthOverrides(const unordered_map<string, Value>& options,
                                        string& out_bearer_token, string& out_api_key);

unordered_map<string, Value> BuildNamespaceAuthOverrideOptions(const string& bearer_token_override,
                                                               const string& api_key_override);

struct LanceNamespaceTarget {
  string endpoint;
  string bearer_token;
  string api_key;
  string delimiter;
  string headers_tsv;
};

struct LanceNamespaceEndpointOptions {
  string endpoint;
  string delimiter;
  string headers_tsv;
  string bearer_token_override;
  string api_key_override;
};

LanceNamespaceTarget ResolveLanceNamespaceTarget(ClientContext& context,
                                                 const LanceNamespaceEndpointOptions& options);

struct LanceNamespaceTableDescription {
  string location;
  vector<string> option_keys;
  vector<string> option_values;
  string error;
};

bool TryLanceNamespaceListTables(ClientContext& context, const LanceNamespaceTarget& target,
                                 const string& namespace_id, vector<string>& out_tables,
                                 string& out_error);

bool TryLanceDirNamespaceListTables(ClientContext& context, const string& root,
                                    vector<string>& out_tables, string& out_error);

LanceDatasetHandle LanceOpenTableDataset(ClientContext& context, const LanceTableEntry& table,
                                         string& out_display_uri, bool at_snapshot = true);

LanceDatasetHandle LanceOpenDatasetInNamespace(ClientContext& context,
                                               const LanceNamespaceTarget& target,
                                               const string& table_id, string& out_table_uri);

LanceDatasetHandle LanceOpenDatasetInDirNamespace(ClientContext& context, const string& root,
                                                  const string& table_id,
                                                  const vector<string>& option_keys,
                                                  const vector<string>& option_values,
                                                  string& out_table_uri);

LanceDatasetHandle LanceOpenDatasetInDirNamespaceWithoutSession(const string& root,
                                                                const string& table_id,
                                                                const vector<string>& option_keys,
                                                                const vector<string>& option_values,
                                                                string& out_table_uri);

bool TryLanceNamespaceDescribeTable(ClientContext& context, const LanceNamespaceTarget& target,
                                    const string& table_id, LanceNamespaceTableDescription& out);

bool TryLanceNamespaceCreateEmptyTable(ClientContext& context, const LanceNamespaceTarget& target,
                                       const string& table_id, LanceNamespaceTableDescription& out);

bool TryLanceNamespaceDropTable(ClientContext& context, const LanceNamespaceTarget& target,
                                const string& table_id, string& out_error);

void ThrowLanceNamespaceCreateTable(const LanceNamespaceTableDescription& description);

void ThrowLanceNamespaceDropTable(const string& error);

void ThrowLanceNamespaceDescribeTable(const string& error);

class LanceResolvedStorageOptions {
public:
  explicit LanceResolvedStorageOptions(ClientContext& context, const string& path);
  static LanceResolvedStorageOptions ForTable(ClientContext& context, const LanceTableEntry& table);

  [[nodiscard]] const string& OpenPath() const {
    return open_path_;
  }
  [[nodiscard]] const string& DisplayUri() const {
    return display_uri_;
  }
  [[nodiscard]] const vector<string>& Keys() const {
    return keys_;
  }
  [[nodiscard]] const vector<string>& Values() const {
    return values_;
  }

private:
  friend class LanceTableStorageOptionsBuilder;

  LanceResolvedStorageOptions() = default;
  static LanceResolvedStorageOptions Built(string open_path, vector<string> keys,
                                           vector<string> values);

  string open_path_;
  string display_uri_;
  vector<string> keys_;
  vector<string> values_;
};

string LanceDirectoryNamespaceDatasetUri(const LanceNamespaceTableConfig& cfg);

static constexpr const char* kLanceCatalogOwnerFile = ".hyleon_catalog_owner";
static constexpr const char* kLanceLegacyCatalogOwnerFile = ".alloy_catalog_owner";

enum class LanceDatasetPresence : uint8_t {
  READABLE,
  MISSING,
  UNREADABLE,
};

string NormalizeLanceStorageLocation(const string& uri);

bool LanceStorageLocationHoldsEntries(ClientContext& context, const string& uri);

bool IsLanceNamespaceServiceLocation(const string& uri);

struct LanceLocationEntry {
  string name;
  string path;
  bool is_directory = false;
};

vector<LanceLocationEntry> ListLanceLocation(ClientContext& context, const string& directory);

bool LanceStorageLocationFileExists(ClientContext& context, const string& path);

inline constexpr const char* kLanceDeletingMarkerFile = ".hyleon_deleting";
inline constexpr const char* kLanceLegacyDeletingMarkerFile = ".alloy_deleting";

int64_t LanceLocationTotalSize(ClientContext& context, const string& directory);

bool LanceStorageLocationMarkedForDeletion(ClientContext& context, const string& dataset);

void RegisterLanceLocationCredentials(ClientContext& context, const string& location);

struct LanceCatalogOwnership {
  string location;
  string owner;
};

bool TryReadLanceCatalogOwner(ClientContext& context, const string& uri, string& out_owner);

bool ClaimLanceStorageLocation(ClientContext& context, const LanceCatalogOwnership& owned);

void ReleaseLanceCatalogOwnership(ClientContext& context, const string& uri, const string& owner);

bool LanceStorageLocationsEqual(const string& resolved_left, const string& resolved_right);

bool LanceStorageLocationContains(const string& resolved_outer, const string& resolved_inner);

void PrunePreviousLanceVersions(ClientContext& context, const string& dataset_path,
                                const vector<string>& option_keys,
                                const vector<string>& option_values);

void RemoveLanceDatasetAt(ClientContext& context, const string& uri);
void RemoveLanceDatasetWithOptions(const string& path, const vector<string>& option_keys,
                                   const vector<string>& option_values);

void RemoveLanceCatalogDatasets(ClientContext& context, const LanceCatalogOwnership& owned,
                                const std::set<std::string>& keep);

}
