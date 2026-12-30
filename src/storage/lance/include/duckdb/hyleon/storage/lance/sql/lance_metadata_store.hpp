#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "hyleon/metadata/metadata_store.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::sql {

void RegisterMetadataOptions(DBConfig& config);

constexpr const char* kHyleonMetadataOptionBackend = "hyleon_metadata_backend";
constexpr const char* kHyleonMetadataOptionPath = "hyleon_metadata_path";
constexpr const char* kHyleonMetadataOptionDsn = "hyleon_metadata_dsn";
constexpr const char* kHyleonDefaultStorageLocation = "hyleon_default_storage_location";
constexpr const char* kHyleonSnapshotOptionTsn = "hyleon_snapshot_tsn";
constexpr const char* kHyleonSnapshotOptionTime = "hyleon_snapshot_time";
constexpr const char* kHyleonMetadataOptionPoolSize = "hyleon_metadata_pool_size";
constexpr const char* kHyleonTransactionOptionTimeoutSeconds = "hyleon_transaction_timeout_seconds";
constexpr const char* kHyleonTransactionOptionSnapshotRetentionSeconds =
    "hyleon_transaction_snapshot_retention_seconds";
constexpr const char* kHyleonTransactionOptionGcTaskClaimSeconds =
    "hyleon_transaction_gc_task_claim_seconds";

inline constexpr int64_t kHyleonTransactionMaxSeconds = 3153600000;

inline const std::array<duckdb::hyleon::extension::SessionOptionSpec, 10>&
HYLEON_METADATA_OPTIONS() {
  static const std::array<duckdb::hyleon::extension::SessionOptionSpec, 10> spec = {{
      {kHyleonMetadataOptionBackend, LogicalTypeId::VARCHAR,
       "Metadata backend for the metadata store: duckdb or postgres", Value("duckdb"), 0,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonMetadataOptionPath, LogicalTypeId::VARCHAR,
       "DuckDB database file of the metadata store", Value(""), 0,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonMetadataOptionDsn, LogicalTypeId::VARCHAR,
       "PostgreSQL connection string of the metadata store", Value(""), 0,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonDefaultStorageLocation, LogicalTypeId::VARCHAR,
       "Root location used to derive a database location when CREATE DATABASE names no LOCATION",
       Value(""), 0, duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonSnapshotOptionTsn, LogicalTypeId::BIGINT,
       "Read-only time travel snapshot TSN; -1 uses the current commit", Value::BIGINT(-1), -1,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonSnapshotOptionTime, LogicalTypeId::VARCHAR,
       "Read-only time travel UTC timestamp (YYYY-MM-DD HH:MM:SS)", Value(""), 0,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonMetadataOptionPoolSize, LogicalTypeId::BIGINT,
       "Maximum PostgreSQL metadata connections per process", Value::BIGINT(8), 1,
       duckdb::hyleon::extension::kSessionOptionUnbounded},
      {kHyleonTransactionOptionTimeoutSeconds, LogicalTypeId::BIGINT,
       "Transaction stale timeout in seconds", Value::BIGINT(86400), 1,
       kHyleonTransactionMaxSeconds},
      {kHyleonTransactionOptionSnapshotRetentionSeconds, LogicalTypeId::BIGINT,
       "Snapshot retention window in seconds; 0 disables time retention", Value::BIGINT(2592000), 0,
       kHyleonTransactionMaxSeconds},
      {kHyleonTransactionOptionGcTaskClaimSeconds, LogicalTypeId::BIGINT,
       "GC task claim TTL in seconds", Value::BIGINT(3600), 1, kHyleonTransactionMaxSeconds},
  }};
  ;
  return spec;
}

::hyleon::metadata::MetadataStore& GetMetadataStore(ClientContext& context);

::hyleon::metadata::MetadataStore& GetAuthMetadataStore(ClientContext& context);

using RoleMetadataCommitAction = std::function<void(ClientContext&)>;

void BeginRoleMetadataSession(ClientContext& context);

void AddRoleMetadataCommitAction(ClientContext& context, RoleMetadataCommitAction action);

bool MetadataStoreConfigured(ClientContext& context);

bool SnapshotOverrideConfigured(ClientContext& context);

std::optional<int64_t> ResolveSnapshotOverride(ClientContext& context,
                                               ::hyleon::metadata::MetadataStore& store);

void RequireWritableSnapshot(ClientContext& context);

string GetDefaultStorageLocation(ClientContext& context);

struct RegistrationPath {
  string catalog;
  string schema;
  string table;
};

void UnregisterTable(ClientContext& context, const RegistrationPath& path);

void UnregisterSchema(ClientContext& context, const RegistrationPath& path);

void InvalidateTableDefaultsAfterWrite(ClientContext& context, const RegistrationPath& path);

void DropMaterializedTableEntry(ClientContext& context, const RegistrationPath& path);

}
