#pragma once

#include "failure.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "sql_metadata.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace hyleon::metadata {

std::string MetadataSchemaDdl(MetadataBackend backend);

inline constexpr int64_t kOldestMigratableMetadataSchemaVersion = 4;

inline constexpr int64_t kNoMetadataSchemaVersion = -1;

inline std::string LegacyTableExistsStatement(const char* table) {
  return "SELECT count(*) FROM information_schema.tables WHERE table_name = '" +
         std::string(table) +
         "' AND table_catalog = current_database() AND table_schema = current_schema()";
}

void CheckMetadataSchemaVersion(int64_t found);

struct MetadataRegistryState {
  bool version_table_present = false;
  int64_t recorded_version = kNoMetadataSchemaVersion;
  int64_t hyleon_table_count = 0;
  bool legacy_version_table_present = false;
  int64_t legacy_recorded_version = kNoMetadataSchemaVersion;
  int64_t legacy_table_count = 0;
};

template <class CountTables, class ReadVersion>
MetadataRegistryState ReadMetadataRegistryState(const CountTables& count_tables,
                                                const ReadVersion& read_version) {
  MetadataRegistryState registry;
  registry.version_table_present = count_tables(kCountMetadataVersionTables) > 0;
  registry.hyleon_table_count = count_tables(kCountMetadataTables);
  if (registry.version_table_present) {
    registry.recorded_version = read_version();
  }
  return registry;
}

template <class CountTables, class ReadVersion>
void ReadLegacyMetadataRegistryState(MetadataRegistryState& registry,
                                     const CountTables& count_tables,
                                     const ReadVersion& read_version) {
  registry.legacy_version_table_present = count_tables(kCountLegacyMetadataVersionTables) > 0;
  registry.legacy_table_count = count_tables(kCountLegacyMetadataTables);
  if (registry.legacy_version_table_present) {
    registry.legacy_recorded_version = read_version();
  }
}

inline void CheckMetadataRegistryVersion(const MetadataRegistryState& registry) {
  if (registry.legacy_table_count > 0 || registry.legacy_version_table_present) {
    if (!registry.legacy_version_table_present) {
      throw MetadataError("metadata: the registry holds " +
                          std::to_string(registry.legacy_table_count) +
                          " legacy metadata table(s) but no alloy_metadata_version table, so the "
                          "schema version it was written with cannot be determined; this build "
                          "refuses to write to it");
    }
    if (registry.version_table_present || registry.hyleon_table_count > 0) {
      throw MetadataError(
          "metadata: the registry holds both legacy and renamed metadata tables; "
          "this build refuses to write to it");
    }
    CheckMetadataSchemaVersion(registry.legacy_recorded_version);
    return;
  }
  if (registry.version_table_present) {
    CheckMetadataSchemaVersion(registry.recorded_version);
    return;
  }
  if (registry.hyleon_table_count > 0) {
    throw MetadataError("metadata: the registry holds " +
                        std::to_string(registry.hyleon_table_count) +
                        " hyleon table(s) but no hyleon_metadata_version table, so the schema "
                        "version it was written with cannot be determined; this build refuses to "
                        "write to it");
  }
}

struct MetadataTableRename {
  const char* old_name;
  const char* new_name;
};

inline constexpr std::array<MetadataTableRename, 17> kMetadataTableRenames{{
    {"alloy_catalog", "hyleon_catalog"},
    {"alloy_schema", "hyleon_schema"},
    {"alloy_table", "hyleon_table"},
    {"alloy_index", "hyleon_index"},
    {"alloy_index_version", "hyleon_index_version"},
    {"alloy_function", "hyleon_function"},
    {"alloy_timestamp_oracle", "hyleon_timestamp_oracle"},
    {"alloy_transaction", "hyleon_transaction"},
    {"alloy_transaction_participant", "hyleon_transaction_participant"},
    {"alloy_transaction_visibility", "hyleon_transaction_visibility"},
    {"alloy_transaction_gc_task", "hyleon_transaction_gc_task"},
    {"alloy_metadata_version", "hyleon_metadata_version"},
    {"alloy_commit", "hyleon_commit"},
    {"alloy_object_version", "hyleon_object_version"},
    {"alloy_table_statistics", "hyleon_table_statistics"},
    {"alloy_partitioned_table", "hyleon_partitioned_table"},
    {"alloy_partition", "hyleon_partition"},
}};

struct MetadataSequenceRename {
  const char* old_name;
  const char* new_name;
  const char* table;
  const char* column;
};

inline constexpr std::array<MetadataSequenceRename, 6> kMetadataSequenceRenames{{
    {"alloy_catalog_id_seq", "hyleon_catalog_id_seq", "hyleon_catalog", "id"},
    {"alloy_schema_id_seq", "hyleon_schema_id_seq", "hyleon_schema", "id"},
    {"alloy_table_id_seq", "hyleon_table_id_seq", "hyleon_table", "id"},
    {"alloy_index_id_seq", "hyleon_index_id_seq", "hyleon_index", "id"},
    {"alloy_function_id_seq", "hyleon_function_id_seq", "hyleon_function", "id"},
    {"alloy_transaction_gc_task_id_seq", "hyleon_transaction_gc_task_id_seq",
     "hyleon_transaction_gc_task", "task_id"},
}};

template <class Execute, class TableExists, class SequenceExists, class RenameSequence>
void RenameLegacyMetadataTablesAndSequences(const Execute& execute, const TableExists& table_exists,
                                            const SequenceExists& sequence_exists,
                                            const RenameSequence& rename_sequence) {
  for (const auto& rename : kMetadataTableRenames) {
    if (table_exists(rename.old_name)) {
      execute("ALTER TABLE " + std::string(rename.old_name) + " RENAME TO " +
              std::string(rename.new_name));
    }
  }
  for (const auto& rename : kMetadataSequenceRenames) {
    if (sequence_exists(rename.old_name)) {
      rename_sequence(rename.old_name, rename.new_name);
    }
  }
}

struct MetadataColumnMigration {
  const char* table;
  const char* column;
  const char* definition;
};

inline constexpr std::array<MetadataColumnMigration, 19> kMetadataColumnMigrations{{
    {"hyleon_catalog", "purge_started_at", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_schema", "purge_started_at", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "statistics_retention", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_table", "purge_started_at", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "dataset_version", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_table", "fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_index", "dataset_version", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_index", "metadata_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_index", "covered_fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_index", "uncovered_fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "catalog_fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "fragments_version", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_transaction_gc_task", "payload", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_transaction_gc_task", "claimed_by", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_transaction_gc_task", "claim_expires_at_unix_seconds", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_transaction_participant", "write_mode", "TEXT NOT NULL DEFAULT 'base_write'"},
    {"hyleon_catalog", "owner_id", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_schema", "owner_id", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_table", "owner_id", "BIGINT NOT NULL DEFAULT 0"},
}};

template <class ColumnPresent, class AddColumn>
void RunMetadataColumnMigrations(const ColumnPresent& present, const AddColumn& add) {
  std::vector<const MetadataColumnMigration*> missing;
  for (const auto& migration : kMetadataColumnMigrations) {
    if (!present(migration.table, migration.column)) {
      missing.push_back(&migration);
    }
  }
  for (const auto* const migration : missing) {
    add("ALTER TABLE " + std::string(migration->table) + " ADD COLUMN " +
        std::string(migration->column) + " " + migration->definition);
  }
}

}
