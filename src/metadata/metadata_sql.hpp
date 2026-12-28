#pragma once

namespace hyleon::metadata::sql {

inline constexpr const char* kListCatalogs =
    "SELECT id, name, location, storage, ownership, endpoint, deleted, created_at, updated_at, "
    "purge_started_at, owner_id FROM hyleon_catalog WHERE deleted = FALSE ORDER BY name";

inline constexpr const char* kListAllCatalogs =
    "SELECT id, name, location, storage, ownership, endpoint, deleted, created_at, updated_at, "
    "purge_started_at, owner_id FROM hyleon_catalog ORDER BY name";

inline constexpr const char* kGetCatalog =
    "SELECT id, name, location, storage, ownership, endpoint, deleted, created_at, updated_at, "
    "purge_started_at, owner_id FROM hyleon_catalog WHERE deleted = FALSE AND name = $1";

inline constexpr const char* kGetCatalogById =
    "SELECT id, name, location, storage, ownership, endpoint, deleted, created_at, updated_at, "
    "purge_started_at, owner_id FROM hyleon_catalog WHERE deleted = FALSE AND id = $1";

inline constexpr const char* kGetDeletedCatalog =
    "SELECT id, name, location, storage, ownership, endpoint, deleted, created_at, updated_at, "
    "purge_started_at, owner_id FROM hyleon_catalog WHERE deleted = TRUE AND name = $1";

inline constexpr const char* kInsertCatalog =
    "INSERT INTO hyleon_catalog (name, location, storage, ownership, endpoint, deleted, "
    "created_at, updated_at, owner_id) "
    "VALUES ($1, $2, $3, $4, $5, FALSE, $6, $6, $7)";

inline constexpr const char* kDeleteCatalog =
    "UPDATE hyleon_catalog SET deleted = TRUE, updated_at = $1 WHERE name = $2 "
    "AND deleted = FALSE";

inline constexpr const char* kDeleteCatalogSchemas =
    "UPDATE hyleon_schema SET deleted = TRUE, updated_at = $1 WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2) AND deleted = FALSE";

inline constexpr const char* kDeleteCatalogTables =
    "UPDATE hyleon_table SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE schema_id IN (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2)) AND deleted = FALSE";

inline constexpr const char* kDeleteCatalogIndexes =
    "UPDATE hyleon_index SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE table_id IN (SELECT id FROM hyleon_table WHERE schema_id IN "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2))) AND deleted = FALSE";

inline constexpr const char* kRestoreCatalog =
    "UPDATE hyleon_catalog SET name = $1, deleted = FALSE, purge_started_at = '', updated_at = $2 "
    "WHERE name = $3 AND deleted = TRUE";

inline constexpr const char* kRestoreCatalogSchemas =
    "UPDATE hyleon_schema SET deleted = FALSE, purge_started_at = '', updated_at = $1 "
    "WHERE catalog_id = (SELECT id FROM hyleon_catalog WHERE name = $2) AND deleted = TRUE";

inline constexpr const char* kRestoreCatalogTables =
    "UPDATE hyleon_table SET deleted = FALSE, purge_started_at = '', version = version + 1, "
    "updated_at = $1 WHERE schema_id IN (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2)) AND deleted = TRUE";

inline constexpr const char* kRestoreCatalogIndexes =
    "UPDATE hyleon_index SET deleted = FALSE, version = version + 1, updated_at = $1 "
    "WHERE table_id IN (SELECT id FROM hyleon_table WHERE schema_id IN "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2))) AND deleted = TRUE";

inline constexpr const char* kBeginPurgeCatalog =
    "UPDATE hyleon_catalog SET purge_started_at = $1, updated_at = $2 WHERE name = $3 "
    "AND deleted = TRUE AND purge_started_at = ''";

inline constexpr const char* kPurgeCatalogStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id IN (SELECT id FROM hyleon_table "
    "WHERE schema_id IN (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE)))";

inline constexpr const char* kPurgeCatalogIndexes =
    "DELETE FROM hyleon_index WHERE table_id IN (SELECT id FROM hyleon_table WHERE schema_id IN "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE)))";

inline constexpr const char* kPurgeCatalogTables =
    "DELETE FROM hyleon_table WHERE schema_id IN (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE))";

inline constexpr const char* kPurgeCatalogSchemas =
    "DELETE FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE)";

inline constexpr const char* kPurgeCatalog =
    "DELETE FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE";

inline constexpr const char* kGetSchema =
    "SELECT id, catalog_id, name, location, deleted, purge_started_at, owner_id FROM hyleon_schema "
    "WHERE deleted = FALSE AND catalog_id = $1 AND name = $2";

inline constexpr const char* kGetSchemaById =
    "SELECT id, catalog_id, name, location, deleted, purge_started_at, owner_id FROM hyleon_schema "
    "WHERE deleted = FALSE AND id = $1";

inline constexpr const char* kGetDeletedSchema =
    "SELECT id, catalog_id, name, location, deleted, purge_started_at, owner_id FROM hyleon_schema "
    "WHERE deleted = TRUE AND catalog_id = $1 AND name = $2";

inline constexpr const char* kListSchemas =
    "SELECT id, catalog_id, name, location, deleted, purge_started_at, owner_id FROM hyleon_schema "
    "WHERE deleted = FALSE AND catalog_id = $1 ORDER BY name";

inline constexpr const char* kListDroppedSchemas =
    "SELECT id, catalog_id, name, location, deleted, purge_started_at, owner_id FROM hyleon_schema "
    "WHERE deleted = TRUE AND catalog_id = $1 ORDER BY name";

inline constexpr const char* kInsertSchema =
    "INSERT INTO hyleon_schema (catalog_id, name, location, deleted, created_at, updated_at, "
    "owner_id) VALUES ($1, $2, $3, FALSE, $4, $4, $5)";

inline constexpr const char* kDeleteSchema =
    "UPDATE hyleon_schema SET deleted = TRUE, updated_at = $1 WHERE catalog_id = $2 "
    "AND name = $3 AND deleted = FALSE";

inline constexpr const char* kDeleteSchemaTables =
    "UPDATE hyleon_table SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE schema_id = (SELECT id FROM hyleon_schema WHERE catalog_id = $2 AND name = $3) "
    "AND deleted = FALSE";

inline constexpr const char* kDeleteSchemaIndexes =
    "UPDATE hyleon_index SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE table_id IN (SELECT id FROM hyleon_table WHERE schema_id = "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = $2 AND name = $3)) AND deleted = FALSE";

inline constexpr const char* kRestoreSchema =
    "UPDATE hyleon_schema SET name = $1, deleted = FALSE, purge_started_at = '', updated_at = $2 "
    "WHERE catalog_id = $3 AND name = $4 AND deleted = TRUE";

inline constexpr const char* kRestoreSchemaTables =
    "UPDATE hyleon_table SET deleted = FALSE, purge_started_at = '', version = version + 1, "
    "updated_at = $1 WHERE schema_id = (SELECT id FROM hyleon_schema WHERE catalog_id = $2 "
    "AND name = $3) AND deleted = TRUE";

inline constexpr const char* kRestoreSchemaIndexes =
    "UPDATE hyleon_index SET deleted = FALSE, version = version + 1, updated_at = $1 "
    "WHERE table_id IN (SELECT id FROM hyleon_table WHERE schema_id = "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = $2 AND name = $3)) AND deleted = TRUE";

inline constexpr const char* kBeginPurgeSchema =
    "UPDATE hyleon_schema SET purge_started_at = $1, updated_at = $2 WHERE catalog_id = $3 "
    "AND name = $4 AND deleted = TRUE AND purge_started_at = ''";

inline constexpr const char* kPurgeSchemaStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id IN (SELECT id FROM hyleon_table "
    "WHERE schema_id = (SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 "
    "AND deleted = TRUE))";

inline constexpr const char* kPurgeSchemaIndexes =
    "DELETE FROM hyleon_index WHERE table_id IN (SELECT id FROM hyleon_table WHERE schema_id = "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = TRUE))";

inline constexpr const char* kPurgeSchemaTables =
    "DELETE FROM hyleon_table WHERE schema_id = (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "$1 "
    "AND name = $2 AND deleted = TRUE)";

inline constexpr const char* kPurgeSchema =
    "DELETE FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = TRUE";

inline constexpr const char* kGetTable =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table "
    "WHERE deleted = FALSE AND schema_id = $1 AND name = $2";

inline constexpr const char* kGetDeletedTable =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table "
    "WHERE deleted = TRUE AND schema_id = $1 AND name = $2";

inline constexpr const char* kGetTableById =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table WHERE id = $1";

inline constexpr const char* kListTables =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table "
    "WHERE deleted = FALSE AND schema_id = $1 ORDER BY name";

inline constexpr const char* kListDroppedTables =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table "
    "WHERE deleted = TRUE AND schema_id = $1 ORDER BY name";

inline constexpr const char* kDeleteDroppedTableStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = TRUE)";

inline constexpr const char* kDeleteDroppedTableIndexes =
    "DELETE FROM hyleon_index WHERE table_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = TRUE)";

inline constexpr const char* kDeleteDroppedTable =
    "DELETE FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = TRUE";

inline constexpr const char* kDeleteReplacedTableStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2)";

inline constexpr const char* kDeleteReplacedTableIndexes =
    "DELETE FROM hyleon_index WHERE table_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2)";
inline constexpr const char* kDeleteReplacedTablePrivileges =
    "DELETE FROM hyleon_privilege WHERE object_type = 'table' AND object_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2)";

inline constexpr const char* kDeleteReplacedTable =
    "DELETE FROM hyleon_table WHERE schema_id = $1 AND name = $2";

inline constexpr const char* kInsertTable =
    "INSERT INTO hyleon_table (schema_id, name, location, snapshot_id, version, deleted, "
    "created_at, updated_at, dataset_version, fragments_json, catalog_fragments_json, "
    "fragments_version, owner_id) "
    "VALUES ($1, $2, $3, $4, 1, FALSE, $5, $5, 0, '', '', 0, $6)";

inline constexpr const char* kDeleteTable =
    "UPDATE hyleon_table SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE schema_id = $2 AND name = $3 AND deleted = FALSE";

inline constexpr const char* kDeleteTableIndexes =
    "UPDATE hyleon_index SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE table_id = (SELECT id FROM hyleon_table WHERE schema_id = $2 AND name = $3) "
    "AND deleted = FALSE";

inline constexpr const char* kRestoreTable =
    "UPDATE hyleon_table SET name = $1, deleted = FALSE, purge_started_at = '', "
    "version = version + 1, updated_at = $2 WHERE schema_id = $3 AND name = $4 AND deleted = TRUE";

inline constexpr const char* kRestoreTableIndexes =
    "UPDATE hyleon_index SET deleted = FALSE, version = version + 1, updated_at = $1 "
    "WHERE table_id = (SELECT id FROM hyleon_table WHERE schema_id = $2 AND name = $3) "
    "AND deleted = TRUE";

inline constexpr const char* kBeginPurgeTable =
    "UPDATE hyleon_table SET purge_started_at = $1, updated_at = $2 WHERE schema_id = $3 "
    "AND name = $4 AND deleted = TRUE AND purge_started_at = ''";

inline constexpr const char* kRenameTable =
    "UPDATE hyleon_table SET name = $1, version = version + 1, updated_at = $2 "
    "WHERE id = $3 AND version = $4 AND deleted = FALSE";

inline constexpr const char* kMoveTable =
    "UPDATE hyleon_table SET schema_id = $1, location = $2, version = version + 1, updated_at = $3 "
    "WHERE id = $4 AND version = $5 AND deleted = FALSE";

inline constexpr const char* kUpdateTableSnapshot =
    "UPDATE hyleon_table SET snapshot_id = $1, version = version + 1, updated_at = $2 "
    "WHERE id = $3 AND version = $4 AND deleted = FALSE";

inline constexpr const char* kUpdateTableFragments =
    "UPDATE hyleon_table SET dataset_version = $1, fragments_json = $2, version = version + 1, "
    "updated_at = $3 WHERE id = $4 AND version = $5 AND deleted = FALSE";

inline constexpr const char* kUpdateTableCatalogFragments =
    "UPDATE hyleon_table SET catalog_fragments_json = $1, fragments_version = $2, updated_at = $3 "
    "WHERE id = $4 AND deleted = FALSE AND fragments_version = $5";

inline constexpr const char* kSetStatisticsRetention =
    "UPDATE hyleon_table SET statistics_retention = $1, version = version + 1, updated_at = $2 "
    "WHERE id = $3 AND version = $4 AND deleted = FALSE";

inline constexpr const char* kUpsertStatistics =
    "INSERT INTO hyleon_table_statistics (table_id, snapshot_id, row_count, column_statistics, "
    "collected_at) VALUES ($1, $2, $3, $4, $5) ON CONFLICT (table_id, snapshot_id) DO UPDATE "
    "SET row_count = excluded.row_count, column_statistics = excluded.column_statistics, "
    "collected_at = excluded.collected_at";

inline constexpr const char* kListStatistics =
    "SELECT snapshot_id, row_count, column_statistics, collected_at "
    "FROM hyleon_table_statistics WHERE table_id = $1 "
    "ORDER BY collected_at DESC, snapshot_id DESC";

inline constexpr const char* kEvictStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id = $1 AND snapshot_id NOT IN ("
    "SELECT snapshot_id FROM hyleon_table_statistics WHERE table_id = $1 "
    "ORDER BY (snapshot_id = (SELECT snapshot_id FROM hyleon_table WHERE id = $1)) DESC, "
    "collected_at DESC, snapshot_id DESC LIMIT $2)";

inline constexpr const char* kInsertIndex =
    "INSERT INTO hyleon_index (table_id, name, index_type, columns_json, params_json, "
    "rows_indexed, "
    "size_bytes, details_json, deleted, version, created_at, updated_at, dataset_version, "
    "metadata_json, covered_fragments_json, uncovered_fragments_json) "
    "VALUES ($1, $2, $3, $4, $5, 0, 0, $6, FALSE, 1, $7, $7, $8, $9, $10, $11) "
    "ON CONFLICT (name) DO NOTHING";

inline constexpr const char* kGetIndex =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index "
    "WHERE deleted = FALSE AND name = $1";

inline constexpr const char* kGetIndexById =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index WHERE id = $1";

inline constexpr const char* kListIndexes =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index "
    "WHERE deleted = FALSE AND table_id = $1 ORDER BY name";

inline constexpr const char* kListAllIndexes =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index "
    "WHERE deleted = FALSE ORDER BY table_id, name";

inline constexpr const char* kListIndexesForTableIncludingDeleted =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index "
    "WHERE table_id = $1 ORDER BY name";

inline constexpr const char* kListDroppedIndexes =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index "
    "WHERE deleted = TRUE AND table_id = $1 ORDER BY name";

inline constexpr const char* kListAllIndexesIncludingDeleted =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index "
    "ORDER BY table_id, name";

inline constexpr const char* kDeleteIndex =
    "DELETE FROM hyleon_index WHERE id = $1 AND version = $2 AND deleted = FALSE";

inline constexpr const char* kUpdateIndex =
    "UPDATE hyleon_index SET rows_indexed = $1, size_bytes = $2, details_json = $3, "
    "version = version + 1, updated_at = $4 WHERE id = $5 AND version = $6 AND deleted = FALSE";

inline constexpr const char* kUpdateIndexMetadata =
    "UPDATE hyleon_index SET rows_indexed = $1, size_bytes = $2, details_json = $3, "
    "dataset_version = $4, metadata_json = $5, covered_fragments_json = $6, "
    "uncovered_fragments_json = $7, version = version + 1, updated_at = $8 "
    "WHERE id = $9 AND version = $10 AND deleted = FALSE";

inline constexpr const char* kGetIndexAtSnapshot =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index_version "
    "WHERE deleted = FALSE AND name = $1 AND valid_from_tsn <= $2 "
    "AND (valid_to_tsn = 0 OR valid_to_tsn > $2) ORDER BY valid_from_tsn DESC LIMIT 1";

inline constexpr const char* kSeedIndexVersions =
    "INSERT INTO hyleon_index_version (id, valid_from_tsn, valid_to_tsn, table_id, name, "
    "index_type, columns_json, params_json, rows_indexed, size_bytes, details_json, deleted, "
    "version, created_at, updated_at, dataset_version, metadata_json, covered_fragments_json, "
    "uncovered_fragments_json) SELECT i.id, 0, 0, i.table_id, i.name, i.index_type, "
    "i.columns_json, i.params_json, i.rows_indexed, i.size_bytes, i.details_json, i.deleted, "
    "i.version, i.created_at, i.updated_at, i.dataset_version, i.metadata_json, "
    "i.covered_fragments_json, i.uncovered_fragments_json FROM hyleon_index i "
    "WHERE i.deleted = FALSE AND NOT EXISTS "
    "(SELECT 1 FROM hyleon_index_version v WHERE v.id = i.id)";

inline constexpr const char* kGetIndexByIdAtSnapshot =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index_version "
    "WHERE deleted = FALSE AND id = $1 AND valid_from_tsn <= $2 "
    "AND (valid_to_tsn = 0 OR valid_to_tsn > $2) ORDER BY valid_from_tsn DESC LIMIT 1";

inline constexpr const char* kListIndexesAtSnapshot =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index_version "
    "WHERE deleted = FALSE AND table_id = $1 AND valid_from_tsn <= $2 "
    "AND (valid_to_tsn = 0 OR valid_to_tsn > $2) ORDER BY name, valid_from_tsn DESC";

inline constexpr const char* kListAllIndexesAtSnapshot =
    "SELECT id, table_id, name, index_type, columns_json, params_json, rows_indexed, size_bytes, "
    "details_json, deleted, version, created_at, updated_at, dataset_version, metadata_json, "
    "covered_fragments_json, uncovered_fragments_json FROM hyleon_index_version "
    "WHERE deleted = FALSE AND valid_from_tsn <= $1 "
    "AND (valid_to_tsn = 0 OR valid_to_tsn > $1) ORDER BY table_id, name, valid_from_tsn DESC";

inline constexpr const char* kInsertIndexVersionById =
    "INSERT INTO hyleon_index_version (id, valid_from_tsn, valid_to_tsn, table_id, name, "
    "index_type, columns_json, params_json, rows_indexed, size_bytes, details_json, deleted, "
    "version, created_at, updated_at, dataset_version, metadata_json, covered_fragments_json, "
    "uncovered_fragments_json) SELECT id, $1, 0, table_id, name, index_type, columns_json, "
    "params_json, rows_indexed, size_bytes, details_json, deleted, version, created_at, "
    "updated_at, dataset_version, metadata_json, covered_fragments_json, uncovered_fragments_json "
    "FROM hyleon_index WHERE id = $2 AND deleted = FALSE";

inline constexpr const char* kCloseIndexVersionById =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE id = $2 AND valid_to_tsn = 0";

inline constexpr const char* kCloseIndexVersionByName =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE name = $2 AND valid_to_tsn = 0";

inline constexpr const char* kCloseIndexVersionsForTable =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE table_id = $2 AND valid_to_tsn = 0";

inline constexpr const char* kCloseIndexVersionsForTableName =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 AND table_id IN "
    "(SELECT id FROM hyleon_table WHERE schema_id = $2 AND name = $3)";

inline constexpr const char* kCloseIndexVersionsForSchema =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 AND table_id IN "
    "(SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE s.catalog_id = $2 AND s.name = $3)";

inline constexpr const char* kCloseIndexVersionsForCatalog =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 AND table_id IN "
    "(SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE s.catalog_id = (SELECT id FROM hyleon_catalog WHERE name = $2))";

inline constexpr const char* kInsertIndexVersionsForTable =
    "INSERT INTO hyleon_index_version (id, valid_from_tsn, valid_to_tsn, table_id, name, "
    "index_type, columns_json, params_json, rows_indexed, size_bytes, details_json, deleted, "
    "version, created_at, updated_at, dataset_version, metadata_json, covered_fragments_json, "
    "uncovered_fragments_json) SELECT id, $1, 0, table_id, name, index_type, columns_json, "
    "params_json, rows_indexed, size_bytes, details_json, deleted, version, created_at, "
    "updated_at, dataset_version, metadata_json, covered_fragments_json, uncovered_fragments_json "
    "FROM hyleon_index WHERE table_id = $2 AND deleted = FALSE";

inline constexpr const char* kInsertIndexVersionsForTableName =
    "INSERT INTO hyleon_index_version (id, valid_from_tsn, valid_to_tsn, table_id, name, "
    "index_type, columns_json, params_json, rows_indexed, size_bytes, details_json, deleted, "
    "version, created_at, updated_at, dataset_version, metadata_json, covered_fragments_json, "
    "uncovered_fragments_json) SELECT i.id, $1, 0, i.table_id, i.name, i.index_type, "
    "i.columns_json, i.params_json, i.rows_indexed, i.size_bytes, i.details_json, i.deleted, "
    "i.version, i.created_at, i.updated_at, i.dataset_version, i.metadata_json, "
    "i.covered_fragments_json, i.uncovered_fragments_json FROM hyleon_index i "
    "JOIN hyleon_table t ON t.id = i.table_id WHERE t.schema_id = $2 AND t.name = $3 "
    "AND i.deleted = FALSE";

inline constexpr const char* kInsertIndexVersionsForSchema =
    "INSERT INTO hyleon_index_version (id, valid_from_tsn, valid_to_tsn, table_id, name, "
    "index_type, columns_json, params_json, rows_indexed, size_bytes, details_json, deleted, "
    "version, created_at, updated_at, dataset_version, metadata_json, covered_fragments_json, "
    "uncovered_fragments_json) SELECT i.id, $1, 0, i.table_id, i.name, i.index_type, "
    "i.columns_json, i.params_json, i.rows_indexed, i.size_bytes, i.details_json, i.deleted, "
    "i.version, i.created_at, i.updated_at, i.dataset_version, i.metadata_json, "
    "i.covered_fragments_json, i.uncovered_fragments_json FROM hyleon_index i "
    "JOIN hyleon_table t ON t.id = i.table_id JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE s.catalog_id = $2 AND s.name = $3 AND i.deleted = FALSE";

inline constexpr const char* kInsertIndexVersionsForCatalog =
    "INSERT INTO hyleon_index_version (id, valid_from_tsn, valid_to_tsn, table_id, name, "
    "index_type, columns_json, params_json, rows_indexed, size_bytes, details_json, deleted, "
    "version, created_at, updated_at, dataset_version, metadata_json, covered_fragments_json, "
    "uncovered_fragments_json) SELECT i.id, $1, 0, i.table_id, i.name, i.index_type, "
    "i.columns_json, i.params_json, i.rows_indexed, i.size_bytes, i.details_json, i.deleted, "
    "i.version, i.created_at, i.updated_at, i.dataset_version, i.metadata_json, "
    "i.covered_fragments_json, i.uncovered_fragments_json FROM hyleon_index i "
    "JOIN hyleon_table t ON t.id = i.table_id JOIN hyleon_schema s ON s.id = t.schema_id "
    "JOIN hyleon_catalog c ON c.id = s.catalog_id WHERE c.name = $2 AND i.deleted = FALSE";

inline constexpr const char* kGetFunction =
    "SELECT id, name, argument_types, return_type, library, content_digest, disabled, created_at, "
    "restore_error FROM hyleon_function WHERE name = $1";

inline constexpr const char* kListFunctions =
    "SELECT id, name, argument_types, return_type, library, content_digest, disabled, created_at, "
    "restore_error FROM hyleon_function ORDER BY name";

inline constexpr const char* kInsertFunction =
    "INSERT INTO hyleon_function (name, argument_types, return_type, library, content_digest, "
    "disabled, restore_error, created_at, updated_at) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $8)";

inline constexpr const char* kUpdateFunction =
    "UPDATE hyleon_function SET argument_types = $1, return_type = $2, library = $3, "
    "content_digest = $4, disabled = $5, restore_error = $6, updated_at = $7 WHERE name = $8";

inline constexpr const char* kSetFunctionRestoreError =
    "UPDATE hyleon_function SET restore_error = $1, updated_at = $2 WHERE name = $3 "
    "AND restore_error IS DISTINCT FROM $1";

inline constexpr const char* kSetFunctionDisabled =
    "UPDATE hyleon_function SET disabled = $1, updated_at = $2 WHERE name = $3 "
    "AND disabled IS DISTINCT FROM $1";

inline constexpr const char* kProbeCatalog =
    "SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = FALSE";

inline constexpr const char* kProbeCatalogDropped =
    "SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE";

inline constexpr const char* kProbeSchema =
    "SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = FALSE";

inline constexpr const char* kProbeSchemaDropped =
    "SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = TRUE";

inline constexpr const char* kProbeTable =
    "SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = FALSE";

inline constexpr const char* kProbeTableDropped =
    "SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = TRUE";

inline constexpr const char* kProbeTableById =
    "SELECT id FROM hyleon_table WHERE id = $1 AND deleted = FALSE";

inline constexpr const char* kProbeIndexById =
    "SELECT id FROM hyleon_index WHERE id = $1 AND deleted = FALSE";

inline constexpr const char* kProbeFunction = "SELECT id FROM hyleon_function WHERE name = $1";

inline constexpr const char* kListLiveSchemasOfCatalogs =
    "SELECT id, catalog_id, name, location, deleted, purge_started_at, owner_id FROM hyleon_schema "
    "WHERE deleted = FALSE AND catalog_id IN (SELECT unnest($1::BIGINT[]))";

inline constexpr const char* kListLiveTablesOfCatalogs =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table WHERE deleted = FALSE "
    "AND schema_id IN (SELECT id FROM hyleon_schema WHERE catalog_id IN (SELECT "
    "unnest($1::BIGINT[])))";

inline constexpr const char* kListDroppedTablesOfCatalogs =
    "SELECT id, schema_id, name, location, version, snapshot_id, deleted, statistics_retention, "
    "purge_started_at, dataset_version, fragments_json, catalog_fragments_json, fragments_version, "
    "owner_id "
    "FROM hyleon_table "
    "WHERE deleted = TRUE AND schema_id IN ("
    "SELECT id FROM hyleon_schema WHERE catalog_id IN (SELECT unnest($1::BIGINT[])) AND deleted = "
    "FALSE "
    "UNION SELECT id FROM hyleon_schema WHERE catalog_id IN (SELECT unnest($1::BIGINT[])) AND "
    "deleted = TRUE)";

inline constexpr const char* kProbeColumn =
    "SELECT 1 FROM information_schema.columns WHERE table_name = $1 AND column_name = $2 "
    "AND table_catalog = current_database() AND table_schema = current_schema()";

inline constexpr const char* kCountMetadataVersionTables =
    "SELECT count(*) FROM information_schema.tables "
    "WHERE table_name = 'hyleon_metadata_version' AND table_catalog = current_database() "
    "AND table_schema = current_schema()";

inline constexpr const char* kCountMetadataTables =
    "SELECT count(*) FROM information_schema.tables WHERE substr(table_name, 1, 7) = 'hyleon_' "
    "AND table_catalog = current_database() AND table_schema = current_schema()";

inline constexpr const char* kCountLegacyMetadataVersionTables =
    "SELECT count(*) FROM information_schema.tables "
    "WHERE table_name = 'alloy_metadata_version' AND table_catalog = current_database() "
    "AND table_schema = current_schema()";

inline constexpr const char* kCountLegacyMetadataTables =
    "SELECT count(*) FROM information_schema.tables WHERE substr(table_name, 1, 6) = 'alloy_' "
    "AND table_catalog = current_database() AND table_schema = current_schema()";

inline constexpr const char* kInsertMetadataVersion =
    "INSERT INTO hyleon_metadata_version (id, schema_version, updated_at) VALUES (1, $1, $2) "
    "ON CONFLICT (id) DO NOTHING";

inline constexpr const char* kUpdateMetadataVersion =
    "UPDATE hyleon_metadata_version SET schema_version = $1, updated_at = $2 WHERE id = 1";

inline constexpr const char* kSelectMetadataVersion =
    "SELECT schema_version FROM hyleon_metadata_version WHERE id = 1";

inline constexpr const char* kSelectLegacyMetadataVersion =
    "SELECT schema_version FROM alloy_metadata_version WHERE id = 1";

inline constexpr const char* kPartitionOverlap =
    "SELECT 1 FROM hyleon_partition WHERE table_id = $1 AND status = 'ACTIVE' "
    "AND lower_bound < $3 AND upper_bound > $2 LIMIT 1";
inline constexpr const char* kInsertPartitionSpec =
    "INSERT INTO hyleon_partitioned_table (table_id, partition_column, partition_method, "
    "boundary_policy, created_at, updated_at) "
    "VALUES ($1, $2, $3, $4, $5, $5)";
inline constexpr const char* kUpdatePartitionVersion =
    "UPDATE hyleon_partition SET dataset_version = $1, row_count = $2, fragment_count = $3, "
    "updated_at = $4 WHERE table_id = $5 AND partition_name = $6 AND dataset_version = $7";
inline constexpr const char* kInsertPartition =
    "INSERT INTO hyleon_partition (table_id, partition_name, lower_bound, upper_bound, location, "
    "created_at, updated_at) "
    "VALUES ($1, $2, $3, $4, $5, $6, $6)";
inline constexpr const char* kGetPartitionSpec =
    "SELECT table_id, partition_column, partition_method, boundary_policy, created_at, updated_at "
    "FROM hyleon_partitioned_table WHERE table_id = $1";
inline constexpr const char* kListPartitions =
    "SELECT table_id, partition_name, lower_bound, upper_bound, location, dataset_version, "
    "row_count, fragment_count, status, created_at, updated_at FROM hyleon_partition "
    "WHERE table_id = $1 ORDER BY lower_bound, upper_bound, partition_name";
inline constexpr const char* kGetPartition =
    "SELECT table_id, partition_name, lower_bound, upper_bound, location, dataset_version, "
    "row_count, fragment_count, status, created_at, updated_at FROM hyleon_partition "
    "WHERE table_id = $1 AND partition_name = $2";

inline constexpr const char* kTimestampOracleSelect =
    "SELECT last_commit_tsn FROM hyleon_timestamp_oracle WHERE id = 1";
inline constexpr const char* kTimestampOracleEnsure =
    "INSERT INTO hyleon_timestamp_oracle (id, last_commit_tsn) VALUES (1, 0) "
    "ON CONFLICT (id) DO NOTHING";
inline constexpr const char* kTimestampOracleIncrement =
    "UPDATE hyleon_timestamp_oracle SET last_commit_tsn = last_commit_tsn + 1 WHERE id = 1";
inline constexpr const char* kTimestampOracleIncrementReturning =
    "UPDATE hyleon_timestamp_oracle SET last_commit_tsn = last_commit_tsn + 1 WHERE id = 1 "
    "RETURNING last_commit_tsn";
inline constexpr const char* kTransactionInsertCommit =
    "INSERT INTO hyleon_commit (commit_tsn, committed_at_unix_seconds) VALUES ($1, $2) "
    "ON CONFLICT (commit_tsn) DO NOTHING";
inline constexpr const char* kTransactionRetentionFloor =
    "SELECT COALESCE(MAX(commit_tsn), 0) FROM hyleon_commit "
    "WHERE committed_at_unix_seconds <= $1";
inline constexpr const char* kTransactionMinActiveWriteSnapshot =
    "SELECT COALESCE(MIN(snapshot_tsn), -1) FROM hyleon_transaction "
    "WHERE state = 'PREPARED'";
inline constexpr const char* kTransactionVisibleVersion =
    "SELECT dataset_version FROM hyleon_transaction_visibility "
    "WHERE table_id = $1 AND commit_tsn <= $2 ORDER BY commit_tsn DESC LIMIT 1";
inline constexpr const char* kTransactionLatestVersion =
    "SELECT dataset_version FROM hyleon_transaction_visibility WHERE table_id = $1 "
    "ORDER BY commit_tsn DESC LIMIT 1";
inline constexpr const char* kTransactionInsertVisibleBaseline =
    "INSERT INTO hyleon_transaction_visibility (table_id, commit_tsn, transaction_id, "
    "dataset_version, dataset_path, memwal_ranges, base_publication_kind, write_mode, "
    "maintenance_cutoff_tsn) "
    "SELECT $1, 0, $4, $2, $3, '', 'logical', 'base_write', 0 WHERE NOT EXISTS "
    "(SELECT 1 FROM hyleon_transaction_visibility WHERE table_id = $1) "
    "ON CONFLICT (table_id, commit_tsn) DO NOTHING";
inline constexpr const char* kTransactionInsertVisible =
    "INSERT INTO hyleon_transaction_visibility (table_id, commit_tsn, transaction_id, "
    "dataset_version, dataset_path, memwal_ranges, base_publication_kind, write_mode, "
    "maintenance_cutoff_tsn) VALUES ($1, $2, $5, $3, $4, $6, $7, $8, $9)";
inline constexpr const char* kTransactionInsertTx =
    "INSERT INTO hyleon_transaction (transaction_id, state, snapshot_tsn, commit_tsn, "
    "created_at, updated_at) VALUES ($1, 'PREPARED', $2, 0, $3, $3)";
inline constexpr const char* kTransactionMarkCommitted =
    "UPDATE hyleon_transaction SET state = 'COMMITTED', commit_tsn = $1, updated_at = $2 "
    "WHERE transaction_id = $3 AND state = 'PREPARED'";
inline constexpr const char* kTransactionMarkAborted =
    "UPDATE hyleon_transaction SET state = 'ABORTED', updated_at = $1 WHERE transaction_id = $2 "
    "AND state = 'PREPARED'";
inline constexpr const char* kTransactionInsertParticipant =
    "INSERT INTO hyleon_transaction_participant (transaction_id, table_id, base_version, "
    "new_version, dataset_path, writes_memwal, write_mode) "
    "VALUES ($1, $2, $3, 0, $4, $5, $6)";
inline constexpr const char* kTransactionInsertParticipantWithRanges =
    "INSERT INTO hyleon_transaction_participant (transaction_id, table_id, base_version, "
    "new_version, dataset_path, writes_memwal, write_mode, memwal_ranges) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)";
inline constexpr const char* kTransactionMarkParticipant =
    "UPDATE hyleon_transaction_participant SET new_version = $1 "
    "WHERE transaction_id = $2 AND table_id = $3";
inline constexpr const char* kTransactionLatestVisibleCommit =
    "SELECT commit_tsn FROM hyleon_transaction_visibility WHERE table_id = $1 "
    "ORDER BY commit_tsn DESC LIMIT 1";
inline constexpr const char* kTransactionLatestVisibleRow =
    "SELECT dataset_version, commit_tsn FROM hyleon_transaction_visibility WHERE table_id = $1 "
    "ORDER BY commit_tsn DESC LIMIT 1";
inline constexpr const char* kTransactionIndexNameById =
    "SELECT name FROM hyleon_index WHERE id = $1";
inline constexpr const char* kTransactionEnsureTx =
    "INSERT INTO hyleon_transaction (transaction_id, state, snapshot_tsn, commit_tsn, "
    "created_at, updated_at) VALUES ($1, 'PREPARED', $2, 0, $3, $3) "
    "ON CONFLICT (transaction_id) DO NOTHING";
inline constexpr const char* kTransactionUpdateParticipantMemWalRanges =
    "UPDATE hyleon_transaction_participant SET memwal_ranges = $1, writes_memwal = TRUE "
    "WHERE transaction_id = $2 AND table_id = $3";
inline constexpr const char* kTransactionUpdateParticipantWriteMode =
    "UPDATE hyleon_transaction_participant SET write_mode = $1 "
    "WHERE transaction_id = $2 AND table_id = $3";
inline constexpr const char* kTransactionSelectParticipantMemWalRanges =
    "SELECT dataset_path, memwal_ranges FROM hyleon_transaction_participant "
    "WHERE transaction_id = $1 AND memwal_ranges <> ''";
inline constexpr const char* kTransactionSelectMemWalVisible =
    "SELECT transaction_id FROM hyleon_transaction_visibility "
    "WHERE table_id = $1 AND commit_tsn <= $2 AND memwal_ranges <> '' "
    "ORDER BY commit_tsn";
inline constexpr const char* kTransactionSelectMemWalRanges =
    "SELECT memwal_ranges FROM hyleon_transaction_visibility "
    "WHERE table_id = $1 AND commit_tsn <= $2 AND memwal_ranges <> '' "
    "ORDER BY commit_tsn";
inline constexpr const char* kTransactionDeleteOrphanVisibility =
    "DELETE FROM hyleon_transaction_visibility WHERE table_id = $1";
inline constexpr const char* kTransactionSelectTxBaselineVisibility =
    "SELECT DISTINCT table_id, dataset_path FROM hyleon_transaction_visibility "
    "WHERE transaction_id = $1 AND commit_tsn = 0";
inline constexpr const char* kTransactionCommitCreateTable =
    "INSERT INTO hyleon_table (id, schema_id, name, location, snapshot_id, version, deleted, "
    "statistics_retention, purge_started_at, created_at, updated_at, dataset_version, "
    "fragments_json, catalog_fragments_json, fragments_version, owner_id) "
    "VALUES ($1, $2, $3, $4, '', 1, FALSE, 0, '', $5, $5, $6, '', '', 0, $7)";
inline constexpr const char* kTransactionCommitDropTable =
    "UPDATE hyleon_table SET deleted = TRUE, version = version + 1, updated_at = $1 WHERE id = $2";
inline constexpr const char* kTransactionCommitDropTableIndexes =
    "UPDATE hyleon_index SET deleted = TRUE, version = version + 1, updated_at = $1 "
    "WHERE table_id = $2 AND deleted = FALSE";
inline constexpr const char* kTransactionCommitRenameTable =
    "UPDATE hyleon_table SET name = $1, version = version + 1, updated_at = $2 "
    "WHERE id = $3 AND deleted = FALSE";
inline constexpr const char* kTransactionRecordGcTask =
    "INSERT INTO hyleon_transaction_gc_task (task_type, table_id, dataset_path, "
    "dataset_version, payload, state, attempts, claimed_by, claim_expires_at_unix_seconds, "
    "created_at, updated_at) "
    "SELECT $1, $2, $3, $4, $5, 'PENDING', 0, '', 0, $6, $6 WHERE NOT EXISTS "
    "(SELECT 1 FROM hyleon_transaction_gc_task WHERE task_type = $1 AND table_id = $2 "
    "AND dataset_path = $3 AND dataset_version = $4 AND state = 'PENDING')";
inline constexpr const char* kTransactionSelectClaimableGcTasks =
    "SELECT task_id, task_type, table_id, dataset_path, dataset_version, payload, attempts "
    "FROM hyleon_transaction_gc_task WHERE state = 'PENDING' "
    "AND (claimed_by = '' OR claim_expires_at_unix_seconds <= $1) ORDER BY task_id LIMIT $2";
inline constexpr const char* kTransactionSelectClaimableGcTasksForUpdate =
    "SELECT task_id, task_type, table_id, dataset_path, dataset_version, payload, attempts "
    "FROM hyleon_transaction_gc_task WHERE state = 'PENDING' "
    "AND (claimed_by = '' OR claim_expires_at_unix_seconds <= $1) ORDER BY task_id LIMIT $2 "
    "FOR UPDATE SKIP LOCKED";
inline constexpr const char* kTransactionClaimGcTask =
    "UPDATE hyleon_transaction_gc_task SET claimed_by = $1, claim_expires_at_unix_seconds = $2, "
    "updated_at = $3 WHERE task_id = $4";
inline constexpr const char* kTransactionDeleteGcTask =
    "DELETE FROM hyleon_transaction_gc_task WHERE task_id = $1 AND claimed_by = $2";
inline constexpr const char* kTransactionFailGcTask =
    "UPDATE hyleon_transaction_gc_task SET attempts = attempts + 1, claimed_by = '', "
    "claim_expires_at_unix_seconds = 0, updated_at = $1 WHERE task_id = $2 AND claimed_by = $3";
inline constexpr const char* kTransactionListVisibleHistory =
    "SELECT commit_tsn, dataset_version, dataset_path, transaction_id, memwal_ranges, "
    "base_publication_kind, write_mode, maintenance_cutoff_tsn "
    "FROM hyleon_transaction_visibility "
    "WHERE table_id = $1 ORDER BY commit_tsn, dataset_version";
inline constexpr const char* kTransactionDeleteVisibilityBefore =
    "DELETE FROM hyleon_transaction_visibility WHERE table_id = $1 AND commit_tsn < $2";
inline constexpr const char* kTransactionDeleteEmptyMemWalVisibilityBefore =
    "DELETE FROM hyleon_transaction_visibility WHERE table_id = $1 AND commit_tsn < $2 "
    "AND memwal_ranges = ''";
inline constexpr const char* kTransactionDeleteVisibilityThrough =
    "DELETE FROM hyleon_transaction_visibility WHERE table_id = $1 AND commit_tsn <= $2";
inline constexpr const char* kTransactionDeleteEmptyMemWalVisibilityThrough =
    "DELETE FROM hyleon_transaction_visibility WHERE table_id = $1 AND commit_tsn <= $2 "
    "AND memwal_ranges = ''";
inline constexpr const char* kTransactionLogicalBasePublicationAfter =
    "SELECT 1 FROM hyleon_transaction_visibility WHERE table_id = $1 "
    "AND base_publication_kind = 'logical' AND commit_tsn > $2 LIMIT 1";
inline constexpr const char* kTransactionNonAppendWriteAfterSnapshot =
    "SELECT 1 FROM hyleon_transaction_visibility WHERE table_id = $1 "
    "AND commit_tsn > $2 AND write_mode <> 'append_only' LIMIT 1";
inline constexpr const char* kTransactionListLedgerTables =
    "SELECT DISTINCT table_id, dataset_path FROM hyleon_transaction_visibility ORDER BY table_id";
inline constexpr const char* kTransactionListParticipants =
    "SELECT table_id, new_version, dataset_path, base_version FROM hyleon_transaction_participant "
    "WHERE transaction_id = $1";
inline constexpr const char* kTransactionListMemWalParticipants =
    "SELECT table_id, dataset_path FROM hyleon_transaction_participant "
    "WHERE transaction_id = $1 AND writes_memwal = TRUE";
inline constexpr const char* kTransactionListStaleTransactions =
    "SELECT DISTINCT t.transaction_id FROM hyleon_transaction t "
    "WHERE t.state = 'PREPARED' AND t.updated_at < $1";
inline constexpr const char* kTransactionTouch =
    "UPDATE hyleon_transaction SET updated_at = $1 WHERE transaction_id = $2";
inline constexpr const char* kTransactionReadSnapshot =
    "SELECT snapshot_tsn FROM hyleon_transaction WHERE transaction_id = $1";
inline constexpr const char* kTransactionReadState =
    "SELECT state FROM hyleon_transaction WHERE transaction_id = $1";
inline constexpr const char* kTransactionActiveBaseParticipant =
    "SELECT 1 FROM hyleon_transaction_participant p JOIN hyleon_transaction t "
    "ON t.transaction_id = p.transaction_id WHERE p.table_id = $1 "
    "AND p.transaction_id <> $2 AND p.write_mode = 'base_write' "
    "AND t.state = 'PREPARED' LIMIT 1";
inline constexpr const char* kTransactionLockTableForBase =
    "SELECT id FROM hyleon_table WHERE id = $1 FOR UPDATE";
inline constexpr const char* kTransactionLiveSchemaByName =
    "SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = FALSE LIMIT 1";
inline constexpr const char* kTransactionLiveSchemaById =
    "SELECT id FROM hyleon_schema WHERE id = $1 AND deleted = FALSE";
inline constexpr const char* kTransactionLiveTableByIdentity =
    "SELECT id FROM hyleon_table WHERE id = $1 AND schema_id = $2 AND name = $3 "
    "AND deleted = FALSE";
inline constexpr const char* kTransactionLiveIndexVersion =
    "SELECT version FROM hyleon_index WHERE id = $1 AND deleted = FALSE";
inline constexpr const char* kTransactionLiveIndexIdByName =
    "SELECT id FROM hyleon_index WHERE name = $1 AND deleted = FALSE LIMIT 1";
inline constexpr const char* kTransactionObjectVersionChangedAfterSnapshot =
    "SELECT 1 FROM hyleon_object_version WHERE "
    "((object_type = 'table' AND schema_id = $1) OR "
    "(object_type = 'schema' AND catalog_id = $2)) "
    "AND (valid_from_tsn > $3 OR (valid_to_tsn <> 0 AND valid_to_tsn > $3)) LIMIT 1";
inline constexpr const char* kTransactionAllocateTableId = "SELECT nextval('hyleon_table_id_seq')";
inline constexpr const char* kTransactionAllocateSchemaId =
    "SELECT nextval('hyleon_schema_id_seq')";
inline constexpr const char* kTransactionCommitCreateSchema =
    "INSERT INTO hyleon_schema (id, catalog_id, name, location, deleted, created_at, updated_at, "
    "owner_id) VALUES ($1, $2, $3, $4, FALSE, $5, $5, $6)";
inline constexpr const char* kTransactionSelectSchemaTableIds =
    "SELECT id FROM hyleon_table WHERE schema_id = $1 AND deleted = FALSE";
inline constexpr const char* kTransactionCommitDeleteIndexByName =
    "DELETE FROM hyleon_index WHERE name = $1";
inline constexpr const char* kTransactionCommitInsertIndex =
    "INSERT INTO hyleon_index (table_id, name, index_type, columns_json, params_json, "
    "details_json, version, deleted, created_at, updated_at) "
    "VALUES ($1, $2, $3, $4, $5, $6, 1, FALSE, $7, $7)";

inline constexpr const char* kObjectVersionInsertSchemaByName =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'schema', s.id, $1, s.catalog_id, 0, "
    "s.name, s.location FROM hyleon_schema s WHERE s.catalog_id = $2 AND s.name = $3";
inline constexpr const char* kObjectVersionInsertTableByName =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'table', t.id, $1, s.catalog_id, "
    "t.schema_id, t.name, t.location FROM hyleon_table t JOIN hyleon_schema s "
    "ON s.id = t.schema_id WHERE t.schema_id = $2 AND t.name = $3";
inline constexpr const char* kObjectVersionInsertTableById =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'table', t.id, $1, s.catalog_id, "
    "t.schema_id, t.name, t.location FROM hyleon_table t JOIN hyleon_schema s "
    "ON s.id = t.schema_id WHERE t.id = $2";
inline constexpr const char* kObjectVersionInsertSchemaById =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'schema', s.id, $1, s.catalog_id, 0, "
    "s.name, s.location FROM hyleon_schema s WHERE s.id = $2";
inline constexpr const char* kObjectVersionInsertSchemaTablesByName =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'table', t.id, $1, s.catalog_id, "
    "t.schema_id, t.name, t.location FROM hyleon_table t JOIN hyleon_schema s "
    "ON s.id = t.schema_id WHERE s.catalog_id = $2 AND s.name = $3 AND t.deleted = FALSE";
inline constexpr const char* kObjectVersionCloseSchemaByName =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'schema' "
    "AND catalog_id = $2 AND name = $3 AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionCloseTableByName =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'table' "
    "AND object_id = (SELECT id FROM hyleon_table WHERE schema_id = $2 AND name = $3) "
    "AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionCloseSchemaTablesByName =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'table' "
    "AND schema_id = (SELECT id FROM hyleon_schema WHERE catalog_id = $2 AND name = $3) "
    "AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionCloseSchemaById =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'schema' "
    "AND object_id = $2 AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionCloseSchemaTablesById =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'table' "
    "AND schema_id = $2 AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionCloseTableById =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'table' "
    "AND object_id = $2 AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionLookupSchema =
    "SELECT object_id, catalog_id, name, location FROM hyleon_object_version "
    "WHERE object_type = 'schema' AND catalog_id = $1 AND name = $2 "
    "AND valid_from_tsn <= $3 AND (valid_to_tsn = 0 OR valid_to_tsn > $3) "
    "ORDER BY valid_from_tsn DESC LIMIT 1";
inline constexpr const char* kObjectVersionLookupTable =
    "SELECT object_id, schema_id, name, location FROM hyleon_object_version "
    "WHERE object_type = 'table' AND schema_id = $1 AND name = $2 "
    "AND valid_from_tsn <= $3 AND (valid_to_tsn = 0 OR valid_to_tsn > $3) "
    "ORDER BY valid_from_tsn DESC LIMIT 1";
inline constexpr const char* kObjectVersionListSchemas =
    "SELECT object_id, catalog_id, name, location FROM hyleon_object_version "
    "WHERE object_type = 'schema' AND catalog_id = $1 "
    "AND valid_from_tsn <= $2 AND (valid_to_tsn = 0 OR valid_to_tsn > $2) ORDER BY name";
inline constexpr const char* kObjectVersionListTables =
    "SELECT object_id, schema_id, name, location FROM hyleon_object_version "
    "WHERE object_type = 'table' AND schema_id = $1 "
    "AND valid_from_tsn <= $2 AND (valid_to_tsn = 0 OR valid_to_tsn > $2) ORDER BY name";

inline constexpr const char* kInsertRole =
    "INSERT INTO hyleon_role (name, superuser, can_login, password_verifier, created_at, "
    "updated_at) VALUES ($1, $2, $3, $4, $5, $5)";
inline constexpr const char* kGetRole =
    "SELECT id, name, superuser, can_login, password_verifier, created_at, updated_at "
    "FROM hyleon_role WHERE name = $1";
inline constexpr const char* kGetRoleById =
    "SELECT id, name, superuser, can_login, password_verifier, created_at, updated_at "
    "FROM hyleon_role WHERE id = $1";
inline constexpr const char* kListRoles =
    "SELECT id, name, superuser, can_login, password_verifier, created_at, updated_at "
    "FROM hyleon_role ORDER BY name";
inline constexpr const char* kUpdateRoleSuperuser =
    "UPDATE hyleon_role SET superuser = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kUpdateRoleCanLogin =
    "UPDATE hyleon_role SET can_login = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kUpdateRolePassword =
    "UPDATE hyleon_role SET password_verifier = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kClearRolePassword =
    "UPDATE hyleon_role SET password_verifier = NULL, updated_at = $1 WHERE name = $2";
inline constexpr const char* kTouchRole = "UPDATE hyleon_role SET updated_at = $1 WHERE name = $2";
inline constexpr const char* kRenameRole =
    "UPDATE hyleon_role SET name = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kDeleteRole = "DELETE FROM hyleon_role WHERE name = $1";
inline constexpr const char* kProbeRoleByName = "SELECT 1 FROM hyleon_role WHERE name = $1";
inline constexpr const char* kProbeRoleById = "SELECT 1 FROM hyleon_role WHERE id = $1";
inline constexpr const char* kRoleOwnsCatalog =
    "SELECT 1 FROM hyleon_catalog WHERE owner_id = $1 LIMIT 1";
inline constexpr const char* kRoleOwnsSchema =
    "SELECT 1 FROM hyleon_schema WHERE owner_id = $1 LIMIT 1";
inline constexpr const char* kRoleOwnsTable =
    "SELECT 1 FROM hyleon_table WHERE owner_id = $1 LIMIT 1";
inline constexpr const char* kRoleGrantorInMember =
    "SELECT 1 FROM hyleon_role_member WHERE grantor_id = $1 LIMIT 1";
inline constexpr const char* kRoleGrantorInPrivilege =
    "SELECT 1 FROM hyleon_privilege WHERE grantor_id = $1 LIMIT 1";
inline constexpr const char* kDeleteRoleMemberships =
    "DELETE FROM hyleon_role_member WHERE role_id = $1 OR member_id = $1";
inline constexpr const char* kDeleteRolePrivileges =
    "DELETE FROM hyleon_privilege WHERE role_id = $1";

inline constexpr const char* kReassignCatalogOwner =
    "UPDATE hyleon_catalog SET owner_id = $1, updated_at = $2 WHERE owner_id = $3";
inline constexpr const char* kReassignSchemaOwner =
    "UPDATE hyleon_schema SET owner_id = $1, updated_at = $2 WHERE owner_id = $3";
inline constexpr const char* kReassignTableOwner =
    "UPDATE hyleon_table SET owner_id = $1, updated_at = $2 WHERE owner_id = $3";
inline constexpr const char* kReassignPrivilegeGrantor =
    "UPDATE hyleon_privilege SET grantor_id = $1 WHERE grantor_id = $2";
inline constexpr const char* kReassignRoleMemberGrantor =
    "UPDATE hyleon_role_member SET grantor_id = $1 WHERE grantor_id = $2";

inline constexpr const char* kDeleteOwnedPrivileges =
    "DELETE FROM hyleon_privilege WHERE role_id = $1 OR grantor_id = $1 OR "
    "(object_type = 'table' AND object_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)) OR "
    "(object_type = 'schema' AND object_id IN ("
    "SELECT id FROM hyleon_schema WHERE owner_id = $1))";
inline constexpr const char* kDeleteOwnedRoleMemberGrantors =
    "DELETE FROM hyleon_role_member WHERE grantor_id = $1";
inline constexpr const char* kCloseOwnedTableVersions =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 "
    "AND object_type = 'table' AND ("
    "schema_id IN (SELECT id FROM hyleon_schema WHERE owner_id = $2) OR "
    "object_id IN (SELECT id FROM hyleon_table WHERE owner_id = $2))";
inline constexpr const char* kCloseOwnedSchemaVersions =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 "
    "AND object_type = 'schema' AND object_id IN "
    "(SELECT id FROM hyleon_schema WHERE owner_id = $2)";
inline constexpr const char* kCloseOwnedIndexVersions =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 "
    "AND table_id IN (SELECT id FROM hyleon_table WHERE owner_id = $2 OR "
    "schema_id IN (SELECT id FROM hyleon_schema WHERE owner_id = $2))";
inline constexpr const char* kDeleteOwnedTableStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedPartitions =
    "DELETE FROM hyleon_partition WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedPartitionedTables =
    "DELETE FROM hyleon_partitioned_table WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedIndexes =
    "DELETE FROM hyleon_index WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedTables =
    "DELETE FROM hyleon_table WHERE id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedSchemas = "DELETE FROM hyleon_schema WHERE owner_id = $1";

inline constexpr const char* kInsertRoleMember =
    "INSERT INTO hyleon_role_member (role_id, member_id, grantor_id) VALUES ($1, $2, $3)";
inline constexpr const char* kGetRoleMember =
    "SELECT id, role_id, member_id, grantor_id FROM hyleon_role_member "
    "WHERE role_id = $1 AND member_id = $2";
inline constexpr const char* kListRoleMembers =
    "SELECT id, role_id, member_id, grantor_id FROM hyleon_role_member "
    "ORDER BY role_id, member_id";
inline constexpr const char* kListRoleMembersForMember =
    "SELECT id, role_id, member_id, grantor_id FROM hyleon_role_member "
    "WHERE member_id = $1 ORDER BY role_id";
inline constexpr const char* kDeleteRoleMember =
    "DELETE FROM hyleon_role_member WHERE role_id = $1 AND member_id = $2";

inline constexpr const char* kInsertPrivilege =
    "INSERT INTO hyleon_privilege (object_type, object_id, role_id, privilege, grantor_id) "
    "VALUES ($1, $2, $3, $4, $5) "
    "ON CONFLICT (object_type, object_id, role_id, privilege) DO NOTHING";
inline constexpr const char* kDeletePrivilege =
    "DELETE FROM hyleon_privilege WHERE object_type = $1 AND object_id = $2 "
    "AND role_id = $3 AND privilege = $4";
inline constexpr const char* kListPrivileges =
    "SELECT object_type, object_id, role_id, privilege, grantor_id FROM hyleon_privilege "
    "WHERE object_type = $1 AND object_id = $2 ORDER BY role_id, privilege";
inline constexpr const char* kListPrivilegesForRole =
    "SELECT object_type, object_id, role_id, privilege, grantor_id FROM hyleon_privilege "
    "WHERE role_id = $1 ORDER BY object_type, object_id, privilege";
inline constexpr const char* kDeletePrivilegesForObject =
    "DELETE FROM hyleon_privilege WHERE object_type = $1 AND object_id = $2";

inline constexpr const char* kSetCatalogOwner =
    "UPDATE hyleon_catalog SET owner_id = $1 WHERE id = $2 AND owner_id <> $1";
inline constexpr const char* kSetSchemaOwner =
    "UPDATE hyleon_schema SET owner_id = $1 WHERE id = $2 AND owner_id <> $1";
inline constexpr const char* kSetTableOwner =
    "UPDATE hyleon_table SET owner_id = $1 WHERE id = $2 AND owner_id <> $1";
inline constexpr const char* kProbeCatalogId = "SELECT 1 FROM hyleon_catalog WHERE id = $1";
inline constexpr const char* kProbeSchemaId = "SELECT 1 FROM hyleon_schema WHERE id = $1";
inline constexpr const char* kProbeAnyTableId = "SELECT 1 FROM hyleon_table WHERE id = $1";
inline constexpr const char* kListUnownedCatalogIds =
    "SELECT id FROM hyleon_catalog WHERE owner_id = 0";
inline constexpr const char* kListUnownedSchemaIds =
    "SELECT id FROM hyleon_schema WHERE owner_id = 0";
inline constexpr const char* kListUnownedTableIds =
    "SELECT id FROM hyleon_table WHERE owner_id = 0";
inline constexpr const char* kClaimUnownedCatalog =
    "UPDATE hyleon_catalog SET owner_id = $1 WHERE owner_id = 0";
inline constexpr const char* kClaimUnownedSchema =
    "UPDATE hyleon_schema SET owner_id = $1 WHERE owner_id = 0";
inline constexpr const char* kClaimUnownedTable =
    "UPDATE hyleon_table SET owner_id = $1 WHERE owner_id = 0";

inline constexpr const char* kPurgeCatalogPrivileges =
    "DELETE FROM hyleon_privilege WHERE "
    "(object_type = 'catalog' AND object_id = (SELECT id FROM hyleon_catalog WHERE name = $1 "
    "AND deleted = TRUE)) OR "
    "(object_type = 'schema' AND object_id IN (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE))) OR "
    "(object_type = 'table' AND object_id IN (SELECT id FROM hyleon_table WHERE schema_id IN "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE))))";
inline constexpr const char* kPurgeSchemaPrivileges =
    "DELETE FROM hyleon_privilege WHERE "
    "(object_type = 'schema' AND object_id = (SELECT id FROM hyleon_schema WHERE catalog_id = $1 "
    "AND name = $2 AND deleted = TRUE)) OR "
    "(object_type = 'table' AND object_id IN (SELECT id FROM hyleon_table WHERE schema_id = "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = TRUE)))";
inline constexpr const char* kPurgeTablePrivileges =
    "DELETE FROM hyleon_privilege WHERE object_type = 'table' AND object_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = TRUE)";

}
