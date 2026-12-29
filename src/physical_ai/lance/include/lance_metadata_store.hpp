#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "duckdb.hpp"
#include "metadata/metadata_store.hpp"
#include "session_option.hpp"

namespace duckdb {

void RegisterMetadataOptions(DBConfig& config);

constexpr const char* HYLEON_METADATA_OPTION_BACKEND = "hyleon_metadata_backend";
constexpr const char* HYLEON_METADATA_OPTION_PATH = "hyleon_metadata_path";
constexpr const char* HYLEON_METADATA_OPTION_DSN = "hyleon_metadata_dsn";
constexpr const char* HYLEON_DEFAULT_STORAGE_LOCATION = "hyleon_default_storage_location";
constexpr const char* HYLEON_SNAPSHOT_OPTION_TSN = "hyleon_snapshot_tsn";
constexpr const char* HYLEON_SNAPSHOT_OPTION_TIME = "hyleon_snapshot_time";
constexpr const char* HYLEON_METADATA_OPTION_POOL_SIZE = "hyleon_metadata_pool_size";
constexpr const char* HYLEON_TRANSACTION_OPTION_TIMEOUT_SECONDS =
    "hyleon_transaction_timeout_seconds";
constexpr const char* HYLEON_TRANSACTION_OPTION_SNAPSHOT_RETENTION_SECONDS =
    "hyleon_transaction_snapshot_retention_seconds";
constexpr const char* HYLEON_TRANSACTION_OPTION_GC_TASK_CLAIM_SECONDS =
    "hyleon_transaction_gc_task_claim_seconds";

inline constexpr int64_t HYLEON_TRANSACTION_MAX_SECONDS = 3153600000;

inline const std::array<physical_ai::SessionOptionSpec, 10>& HYLEON_METADATA_OPTIONS() {
  static const std::array<physical_ai::SessionOptionSpec, 10> spec = {{
      {HYLEON_METADATA_OPTION_BACKEND, LogicalTypeId::VARCHAR,
       "Metadata backend for the metadata store: duckdb or postgres", Value("duckdb"), 0,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_METADATA_OPTION_PATH, LogicalTypeId::VARCHAR,
       "DuckDB database file of the metadata store", Value(""), 0,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_METADATA_OPTION_DSN, LogicalTypeId::VARCHAR,
       "PostgreSQL connection string of the metadata store", Value(""), 0,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_DEFAULT_STORAGE_LOCATION, LogicalTypeId::VARCHAR,
       "Root location used to derive a database location when CREATE DATABASE names no LOCATION",
       Value(""), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_SNAPSHOT_OPTION_TSN, LogicalTypeId::BIGINT,
       "Read-only time travel snapshot TSN; -1 uses the current commit", Value::BIGINT(-1), -1,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_SNAPSHOT_OPTION_TIME, LogicalTypeId::VARCHAR,
       "Read-only time travel UTC timestamp (YYYY-MM-DD HH:MM:SS)", Value(""), 0,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_METADATA_OPTION_POOL_SIZE, LogicalTypeId::BIGINT,
       "Maximum PostgreSQL metadata connections per process", Value::BIGINT(8), 1,
       physical_ai::SESSION_OPTION_UNBOUNDED},
      {HYLEON_TRANSACTION_OPTION_TIMEOUT_SECONDS, LogicalTypeId::BIGINT,
       "Transaction stale timeout in seconds", Value::BIGINT(86400), 1,
       HYLEON_TRANSACTION_MAX_SECONDS},
      {HYLEON_TRANSACTION_OPTION_SNAPSHOT_RETENTION_SECONDS, LogicalTypeId::BIGINT,
       "Snapshot retention window in seconds; 0 disables time retention", Value::BIGINT(2592000), 0,
       HYLEON_TRANSACTION_MAX_SECONDS},
      {HYLEON_TRANSACTION_OPTION_GC_TASK_CLAIM_SECONDS, LogicalTypeId::BIGINT,
       "GC task claim TTL in seconds", Value::BIGINT(3600), 1, HYLEON_TRANSACTION_MAX_SECONDS},
  }};
  ;
  return spec;
}

hyleon::metadata::MetadataStore& GetMetadataStore(ClientContext& context);

hyleon::metadata::MetadataStore& GetAuthMetadataStore(ClientContext& context);

using RoleMetadataCommitAction = std::function<void(ClientContext&)>;

void BeginRoleMetadataSession(ClientContext& context);

void AddRoleMetadataCommitAction(ClientContext& context, RoleMetadataCommitAction action);

bool MetadataStoreConfigured(ClientContext& context);

bool SnapshotOverrideConfigured(ClientContext& context);

std::optional<int64_t> ResolveSnapshotOverride(ClientContext& context,
                                               hyleon::metadata::MetadataStore& store);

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
