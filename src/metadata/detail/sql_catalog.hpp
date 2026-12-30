#pragma once

namespace hyleon::metadata::detail {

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

}
