#include "hyleon/metadata/metadata_store.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "detail/backend_factory.hpp"
#include "detail/ddl.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/metadata/metadata_names.hpp"
#include "hyleon/metadata/metadata_types.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::metadata {

namespace {

std::string IdColumn(bool duckdb_backend, const char* sequence) {
  if (!duckdb_backend) {
    return "BIGSERIAL PRIMARY KEY";
  }
  return std::string("BIGINT PRIMARY KEY DEFAULT nextval('") + sequence + "')";
}

std::string PartitionTablesDdl() {
  return R"SQL(CREATE TABLE IF NOT EXISTS hyleon_partitioned_table (
  table_id BIGINT PRIMARY KEY,
  partition_column TEXT NOT NULL,
  partition_method TEXT NOT NULL,
  boundary_policy TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_partition (
  table_id BIGINT NOT NULL,
  partition_name TEXT NOT NULL,
  lower_bound BIGINT NOT NULL,
  upper_bound BIGINT NOT NULL,
  location TEXT NOT NULL,
  dataset_version BIGINT NOT NULL DEFAULT 0,
  row_count BIGINT NOT NULL DEFAULT 0,
  fragment_count BIGINT NOT NULL DEFAULT 0,
  status TEXT NOT NULL DEFAULT 'ACTIVE',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  PRIMARY KEY (table_id, partition_name)
);
CREATE TABLE IF NOT EXISTS hyleon_table_statistics (
  table_id BIGINT NOT NULL,
  snapshot_id TEXT NOT NULL,
  row_count BIGINT NOT NULL,
  column_statistics TEXT NOT NULL DEFAULT '',
  collected_at TEXT NOT NULL,
  PRIMARY KEY (table_id, snapshot_id)
);
)SQL";
}

std::string SchemaDdl(bool duckdb_backend) {
  std::string ddl = "\n";
  if (duckdb_backend) {
    ddl += R"SQL(CREATE SEQUENCE IF NOT EXISTS hyleon_catalog_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_schema_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_table_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_index_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_function_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_transaction_gc_task_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_role_id_seq;
CREATE SEQUENCE IF NOT EXISTS hyleon_role_member_id_seq;
)SQL";
  }
  ddl += R"SQL(CREATE TABLE IF NOT EXISTS hyleon_catalog (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_catalog_id_seq");
  ddl += R"SQL(,
  name TEXT NOT NULL UNIQUE,
  location TEXT NOT NULL,
  storage TEXT NOT NULL,
  ownership TEXT NOT NULL,
  endpoint TEXT NOT NULL DEFAULT '',
  deleted BOOLEAN NOT NULL DEFAULT FALSE,
  purge_started_at TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  owner_id BIGINT NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS hyleon_schema (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_schema_id_seq");
  ddl += R"SQL(,
  catalog_id BIGINT NOT NULL,
  name TEXT NOT NULL,
  location TEXT NOT NULL,
  deleted BOOLEAN NOT NULL DEFAULT FALSE,
  purge_started_at TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  owner_id BIGINT NOT NULL DEFAULT 0,
  UNIQUE (catalog_id, name)
);
CREATE TABLE IF NOT EXISTS hyleon_table (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_table_id_seq");
  ddl += R"SQL(,
  schema_id BIGINT NOT NULL,
  name TEXT NOT NULL,
  location TEXT NOT NULL,
  snapshot_id TEXT NOT NULL DEFAULT '',
  version BIGINT NOT NULL DEFAULT 1,
  deleted BOOLEAN NOT NULL DEFAULT FALSE,
  statistics_retention BIGINT NOT NULL DEFAULT 0,
  purge_started_at TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  dataset_version BIGINT NOT NULL DEFAULT 0,
  fragments_json TEXT NOT NULL DEFAULT '',
  catalog_fragments_json TEXT NOT NULL DEFAULT '',
  fragments_version BIGINT NOT NULL DEFAULT 0,
  owner_id BIGINT NOT NULL DEFAULT 0,
  UNIQUE (schema_id, name)
);
)SQL";
  ddl += PartitionTablesDdl();
  ddl += R"SQL(CREATE TABLE IF NOT EXISTS hyleon_index (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_index_id_seq");
  ddl += R"SQL(,
  table_id BIGINT NOT NULL,
  name TEXT NOT NULL UNIQUE,
  index_type TEXT NOT NULL,
  columns_json TEXT NOT NULL DEFAULT '',
  params_json TEXT NOT NULL DEFAULT '',
  rows_indexed BIGINT NOT NULL DEFAULT 0,
  size_bytes BIGINT NOT NULL DEFAULT 0,
  details_json TEXT NOT NULL DEFAULT '',
  deleted BOOLEAN NOT NULL DEFAULT FALSE,
  version BIGINT NOT NULL DEFAULT 1,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  dataset_version BIGINT NOT NULL DEFAULT 0,
  metadata_json TEXT NOT NULL DEFAULT '',
  covered_fragments_json TEXT NOT NULL DEFAULT '',
  uncovered_fragments_json TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS hyleon_function (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_function_id_seq");
  ddl += R"SQL(,
  name TEXT NOT NULL UNIQUE,
  argument_types TEXT NOT NULL,
  return_type TEXT NOT NULL,
  library TEXT NOT NULL,
  content_digest TEXT NOT NULL,
  disabled BOOLEAN NOT NULL DEFAULT FALSE,
  restore_error TEXT NOT NULL DEFAULT '',
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_timestamp_oracle (
  id INTEGER PRIMARY KEY CHECK (id = 1),
  last_commit_tsn BIGINT NOT NULL
);
INSERT INTO hyleon_timestamp_oracle (id, last_commit_tsn) SELECT 1, 0
WHERE NOT EXISTS (SELECT 1 FROM hyleon_timestamp_oracle WHERE id = 1);
CREATE TABLE IF NOT EXISTS hyleon_transaction (
  transaction_id TEXT PRIMARY KEY,
  state TEXT NOT NULL,
  snapshot_tsn BIGINT NOT NULL DEFAULT 0,
  commit_tsn BIGINT NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_transaction_participant (
  transaction_id TEXT NOT NULL,
  table_id BIGINT NOT NULL,
  base_version BIGINT NOT NULL,
  new_version BIGINT NOT NULL DEFAULT 0,
  dataset_path TEXT NOT NULL DEFAULT '',
  writes_memwal BOOLEAN NOT NULL DEFAULT FALSE,
  memwal_ranges TEXT NOT NULL DEFAULT '',
  write_mode TEXT NOT NULL DEFAULT 'base_write',
  PRIMARY KEY (transaction_id, table_id)
);
CREATE TABLE IF NOT EXISTS hyleon_transaction_visibility (
  table_id BIGINT NOT NULL,
  commit_tsn BIGINT NOT NULL,
  transaction_id TEXT NOT NULL DEFAULT '',
  dataset_version BIGINT NOT NULL,
  dataset_path TEXT NOT NULL DEFAULT '',
  memwal_ranges TEXT NOT NULL DEFAULT '',
  base_publication_kind TEXT NOT NULL DEFAULT '',
  write_mode TEXT NOT NULL DEFAULT '',
  maintenance_cutoff_tsn BIGINT NOT NULL DEFAULT 0,
  PRIMARY KEY (table_id, commit_tsn)
);
CREATE TABLE IF NOT EXISTS hyleon_transaction_gc_task (
  task_id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_transaction_gc_task_id_seq");
  ddl += R"SQL(,
  task_type TEXT NOT NULL,
  table_id BIGINT NOT NULL,
  dataset_path TEXT NOT NULL,
  dataset_version BIGINT NOT NULL DEFAULT 0,
  payload TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'PENDING',
  attempts BIGINT NOT NULL DEFAULT 0,
  claimed_by TEXT NOT NULL DEFAULT '',
  claim_expires_at_unix_seconds BIGINT NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_role (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_role_id_seq");
  ddl += R"SQL(,
  name TEXT NOT NULL UNIQUE,
  superuser BOOLEAN NOT NULL DEFAULT FALSE,
  can_login BOOLEAN NOT NULL DEFAULT FALSE,
  password_verifier TEXT,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_role_member (
  id )SQL";
  ddl += IdColumn(duckdb_backend, "hyleon_role_member_id_seq");
  ddl += R"SQL(,
  role_id BIGINT NOT NULL,
  member_id BIGINT NOT NULL,
  grantor_id BIGINT NOT NULL,
  UNIQUE (role_id, member_id)
);
CREATE TABLE IF NOT EXISTS hyleon_privilege (
  object_type TEXT NOT NULL,
  object_id BIGINT NOT NULL,
  role_id BIGINT NOT NULL,
  privilege TEXT NOT NULL,
  grantor_id BIGINT NOT NULL,
  PRIMARY KEY (object_type, object_id, role_id, privilege)
);
CREATE TABLE IF NOT EXISTS hyleon_metadata_version (
  id INTEGER PRIMARY KEY CHECK (id = 1),
  schema_version BIGINT NOT NULL,
  updated_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_commit (
  commit_tsn BIGINT PRIMARY KEY,
  committed_at_unix_seconds BIGINT NOT NULL
);
CREATE TABLE IF NOT EXISTS hyleon_object_version (
  object_type TEXT NOT NULL,
  object_id BIGINT NOT NULL,
  valid_from_tsn BIGINT NOT NULL,
  valid_to_tsn BIGINT NOT NULL DEFAULT 0,
  catalog_id BIGINT NOT NULL DEFAULT 0,
  schema_id BIGINT NOT NULL DEFAULT 0,
  name TEXT NOT NULL,
  location TEXT NOT NULL DEFAULT '',
  PRIMARY KEY (object_type, object_id, valid_from_tsn)
);
CREATE TABLE IF NOT EXISTS hyleon_index_version (
  id BIGINT NOT NULL,
  valid_from_tsn BIGINT NOT NULL,
  valid_to_tsn BIGINT NOT NULL DEFAULT 0,
  table_id BIGINT NOT NULL,
  name TEXT NOT NULL,
  index_type TEXT NOT NULL,
  columns_json TEXT NOT NULL DEFAULT '',
  params_json TEXT NOT NULL DEFAULT '',
  rows_indexed BIGINT NOT NULL DEFAULT 0,
  size_bytes BIGINT NOT NULL DEFAULT 0,
  details_json TEXT NOT NULL DEFAULT '',
  deleted BOOLEAN NOT NULL DEFAULT FALSE,
  version BIGINT NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL DEFAULT '',
  updated_at TEXT NOT NULL DEFAULT '',
  dataset_version BIGINT NOT NULL DEFAULT 0,
  metadata_json TEXT NOT NULL DEFAULT '',
  covered_fragments_json TEXT NOT NULL DEFAULT '',
  uncovered_fragments_json TEXT NOT NULL DEFAULT '',
  PRIMARY KEY (id, valid_from_tsn)
);
INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, catalog_id, schema_id, name, location)
SELECT 'schema', s.id, 0, s.catalog_id, 0, s.name, s.location FROM hyleon_schema s
WHERE s.deleted = FALSE AND NOT EXISTS (SELECT 1 FROM hyleon_object_version v
WHERE v.object_type = 'schema' AND v.object_id = s.id);
INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, catalog_id, schema_id, name, location)
SELECT 'table', t.id, 0, s.catalog_id, t.schema_id, t.name, t.location FROM hyleon_table t
JOIN hyleon_schema s ON s.id = t.schema_id
WHERE t.deleted = FALSE AND NOT EXISTS (SELECT 1 FROM hyleon_object_version v
WHERE v.object_type = 'table' AND v.object_id = t.id);
)SQL";
  return ddl;
}

}

std::string MetadataSchemaDdl(MetadataBackend backend) {
  return SchemaDdl(backend != MetadataBackend::Postgres);
}

void CheckMetadataSchemaVersion(int64_t found) {
  if (found == kMetadataSchemaVersion) {
    return;
  }
  if (found > kMetadataSchemaVersion) {
    throw MetadataError("metadata: the registry was written with schema version " +
                        std::to_string(found) + ", which is newer than version " +
                        std::to_string(kMetadataSchemaVersion) +
                        " this build reads; open it with a build that speaks it");
  }
  if (found == kNoMetadataSchemaVersion) {
    return;
  }
  if (found >= kOldestMigratableMetadataSchemaVersion) {
    return;
  }
  throw MetadataError("metadata: the registry records schema version " + std::to_string(found) +
                      ", and there is no migration from it to version " +
                      std::to_string(kMetadataSchemaVersion) +
                      "; this build refuses to read a layout it cannot bring forward");
}

namespace {

template <std::size_t Count>
std::string_view LookupName(const std::array<MetadataNameEntry, Count>& entries, const char* table,
                            int value) {
  for (const auto& entry : entries) {
    if (entry.value == value) {
      return entry.canonical;
    }
  }
  throw duckdb::InternalException("%s holds no name for the value %d", table, value);
}

template <std::size_t Count>
std::optional<int> LookupValue(const std::array<MetadataNameEntry, Count>& entries,
                               std::string_view text) {
  for (const auto& entry : entries) {
    if (::hyleon::common::text::EqualFold(text, entry.canonical)) {
      return entry.value;
    }
    for (const auto alias : entry.aliases) {
      if (::hyleon::common::text::EqualFold(text, alias)) {
        return entry.value;
      }
    }
  }
  return std::nullopt;
}

template <std::size_t Count>
std::vector<std::string_view> SpokenNames(const std::array<MetadataNameEntry, Count>& entries) {
  std::vector<std::string_view> names;
  for (const auto& entry : entries) {
    names.push_back(entry.canonical);
    for (const auto alias : entry.aliases) {
      names.push_back(alias);
    }
  }
  return names;
}

}

std::string_view NameOf(MetadataBackend value) {
  return LookupName(names::kMetadataBackends, "the metadata backend table",
                    static_cast<int>(value));
}

std::string_view NameOf(CatalogStorage value) {
  return LookupName(names::kCatalogStorages, "the catalog storage table", static_cast<int>(value));
}

std::string_view NameOf(CatalogOwnership value) {
  return LookupName(names::kCatalogOwnerships, "the catalog ownership table",
                    static_cast<int>(value));
}

std::optional<MetadataBackend> ParseMetadataBackend(std::string_view text) {
  const auto value = LookupValue(names::kMetadataBackends, text);
  if (!value) {
    return std::nullopt;
  }
  return static_cast<MetadataBackend>(*value);
}

std::optional<CatalogStorage> ParseCatalogStorage(std::string_view text) {
  const auto value = LookupValue(names::kCatalogStorages, text);
  if (!value) {
    return std::nullopt;
  }
  return static_cast<CatalogStorage>(*value);
}

std::optional<CatalogOwnership> ParseCatalogOwnership(std::string_view text) {
  const auto value = LookupValue(names::kCatalogOwnerships, text);
  if (!value) {
    return std::nullopt;
  }
  return static_cast<CatalogOwnership>(*value);
}

std::string AcceptableNames(MetadataBackend value) {
  static_cast<void>(value);
  return duckdb::StringUtil::Join(SpokenNames(names::kMetadataBackends), ", ",
                                  [](std::string_view name) { return std::string(name); });
}

std::string AcceptableNames(CatalogStorage value) {
  static_cast<void>(value);
  return duckdb::StringUtil::Join(SpokenNames(names::kCatalogStorages), ", ",
                                  [](std::string_view name) { return std::string(name); });
}

std::string AcceptableNames(CatalogOwnership value) {
  static_cast<void>(value);
  return duckdb::StringUtil::Join(SpokenNames(names::kCatalogOwnerships), ", ",
                                  [](std::string_view name) { return std::string(name); });
}

std::unique_ptr<MetadataStore> CreateMetadataStore(const MetadataConfig& config) {
  switch (config.backend) {
    case MetadataBackend::Postgres:
      return CreatePostgresMetadataStore(config);
    case MetadataBackend::Duckdb:
    default:
      return CreateDuckdbMetadataStore(config);
  }
}

}
