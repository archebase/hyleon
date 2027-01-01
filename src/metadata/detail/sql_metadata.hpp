#pragma once

namespace hyleon::metadata {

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
inline constexpr const char* kObjectVersionCloseCatalogSchemas =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'schema' "
    "AND catalog_id = (SELECT id FROM hyleon_catalog WHERE name = $2) "
    "AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionCloseCatalogTables =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE object_type = 'table' "
    "AND catalog_id = (SELECT id FROM hyleon_catalog WHERE name = $2) "
    "AND valid_to_tsn = 0";
inline constexpr const char* kObjectVersionInsertCatalogSchemas =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'schema', s.id, $1, s.catalog_id, 0, "
    "s.name, s.location FROM hyleon_schema s WHERE s.catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2 AND deleted = FALSE) AND s.deleted = FALSE";
inline constexpr const char* kObjectVersionInsertCatalogTables =
    "INSERT INTO hyleon_object_version (object_type, object_id, valid_from_tsn, "
    "catalog_id, schema_id, name, location) SELECT 'table', t.id, $1, s.catalog_id, "
    "t.schema_id, t.name, t.location FROM hyleon_table t JOIN hyleon_schema s "
    "ON s.id = t.schema_id WHERE s.catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $2 AND deleted = FALSE) "
    "AND s.deleted = FALSE AND t.deleted = FALSE";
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

}
