#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"

#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <cstdint>
#include <span>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::index {

namespace {

using ::hyleon::metadata::IndexInfo;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::TableInfo;
using ::hyleon::metadata::WriteResult;

struct SnapshotGuard {
  explicit SnapshotGuard(LanceTableMetadataSnapshot* snapshot_p) : snapshot(snapshot_p) {}
  ~SnapshotGuard() {
    if (snapshot != nullptr) {
      lance_free_index_metadata_snapshot(snapshot);
    }
  }
  SnapshotGuard(const SnapshotGuard&) = delete;
  SnapshotGuard& operator=(const SnapshotGuard&) = delete;
  SnapshotGuard(SnapshotGuard&&) = delete;
  SnapshotGuard& operator=(SnapshotGuard&&) = delete;

  LanceTableMetadataSnapshot* snapshot;
};

bool SyncTableFragments(MetadataStore& store, const TableInfo& table_row,
                        const LanceTableMetadataSnapshot& snapshot) {
  TableInfo table = table_row;
  for (int attempt = 0; attempt < 8; attempt++) {
    if (table.dataset_version > snapshot.dataset_version) {
      return true;
    }
    const auto result = store.UpdateTableFragments(
        table.id, snapshot.dataset_version,
        snapshot.fragments_json == nullptr ? string() : string(snapshot.fragments_json),
        table.version);
    if (result == WriteResult::Changed) {
      return true;
    }
    if (result == WriteResult::NotFound) {
      return false;
    }
    if (attempt == 7 || !store.GetTableById(table.id, table)) {
      throw SerializationException("Table metadata changed concurrently: retry CREATE INDEX");
    }
  }
  return true;
}

void SyncIndexRows(MetadataStore& store, int64_t table_id,
                   const LanceTableMetadataSnapshot& snapshot) {
  const std::span<const LanceIndexMetadataRow> rows(snapshot.indices, snapshot.indices_len);
  auto indexes = store.ListIndexes(table_id);
  for (auto& index : indexes) {
    const LanceIndexMetadataRow* snapshot_index = nullptr;
    for (const auto& candidate : rows) {
      if (candidate.name != nullptr && index.name == candidate.name) {
        snapshot_index = &candidate;
        break;
      }
    }
    if (snapshot_index == nullptr) {
      continue;
    }
    IndexInfo current = index;
    for (int attempt = 0; attempt < 8; attempt++) {
      if (current.dataset_version > snapshot.dataset_version) {
        break;
      }
      const auto details = current.details_json.empty() ? string("{}") : current.details_json;
      const auto result = store.UpdateIndexMetadata(
          current.id, snapshot_index->rows_indexed, snapshot_index->size_bytes, details,
          snapshot.dataset_version,
          snapshot_index->metadata_json == nullptr ? string()
                                                   : string(snapshot_index->metadata_json),
          snapshot_index->covered_fragments_json == nullptr
              ? string()
              : string(snapshot_index->covered_fragments_json),
          snapshot_index->uncovered_fragments_json == nullptr
              ? string()
              : string(snapshot_index->uncovered_fragments_json),
          current.version);
      if (result == WriteResult::Changed) {
        break;
      }
      if (result == WriteResult::NotFound) {
        break;
      }
      if (attempt == 7 || !store.GetIndexById(current.id, current)) {
        throw SerializationException("Index metadata changed concurrently: retry CREATE INDEX");
      }
    }
  }
}

void SyncMetadata(ClientContext& context, const TableInfo& table_row, void* dataset) {
  auto& store = GetMetadataStore(context);
  LanceTableMetadataSnapshot* snapshot = nullptr;
  const auto rc = lance_dataset_export_index_metadata(dataset, &snapshot);
  if (rc != 0 || snapshot == nullptr) {
    throw IOException("Failed to export Lance index metadata" + LanceFormatErrorSuffix());
  }
  const SnapshotGuard guard{snapshot};
  if (!SyncTableFragments(store, table_row, *snapshot)) {
    return;
  }
  SyncIndexRows(store, table_row.id, *snapshot);
}

}

namespace {

optional<TableInfo> FindRegistryTableByLocation(ClientContext& context, const string& location) {
  if (!MetadataStoreConfigured(context)) {
    return {};
  }
  const auto wanted = ::hyleon::common::text::TrimTrailingSlashes(location);
  auto& store = GetMetadataStore(context);
  for (const auto& catalog : store.ListCatalogs()) {
    for (const auto& schema : store.ListSchemas(catalog.id)) {
      for (const auto& table : store.ListTables(schema.id)) {
        const auto resolved = LanceResolveRegistryLocation(catalog.location, table.location);
        if (::hyleon::common::text::TrimTrailingSlashes(resolved) == wanted ||
            ::hyleon::common::text::TrimTrailingSlashes(table.location) == wanted) {
          return table;
        }
      }
    }
  }
  return {};
}

}

void LanceSyncTableIndexMetadataRow(ClientContext& context,
                                    const ::hyleon::metadata::TableInfo& table, void* dataset) {
  SyncMetadata(context, table, dataset);
}

void LanceSyncIndexMetadataAfterCommit(ClientContext& context, const string& location,
                                       const vector<string>& option_keys,
                                       const vector<string>& option_values) {
  auto table = FindRegistryTableByLocation(context, location);
  if (!table.has_value()) {
    return;
  }
  const LanceDatasetHandle handle =
      LanceOpenResolvedDataset(context, location, option_keys, option_values);
  if (!handle) {
    return;
  }
  SyncMetadata(context, *table, handle.Handle());
}

void LanceSyncTableIndexMetadata(ClientContext& context, const LanceTableEntry& table,
                                 const string& display_uri, void* dataset) {
  (void)display_uri;
  if (!MetadataStoreConfigured(context) || dataset == nullptr) {
    return;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::ResolvedTableEntry resolved;
  if (!::hyleon::metadata::ResolveCatalogTable(store, table.catalog.GetName().GetIdentifierName(),
                                               table.schema.name.GetIdentifierName(),
                                               table.name.GetIdentifierName(), resolved)) {
    return;
  }
  SyncMetadata(context, resolved.table, dataset);
}

}
