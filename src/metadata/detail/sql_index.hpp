#pragma once

namespace hyleon::metadata {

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

inline constexpr const char* kProbeTableByIdIncludingDropped =
    "SELECT id FROM hyleon_table WHERE id = $1";

inline constexpr const char* kProbeIndexById =
    "SELECT id FROM hyleon_index WHERE id = $1 AND deleted = FALSE";

inline constexpr const char* kProbeFunction = "SELECT id FROM hyleon_function WHERE name = $1";

}
