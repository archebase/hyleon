#pragma once

namespace hyleon::metadata {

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

inline constexpr const char* kTimestampOracleLock =
    "SELECT last_commit_tsn FROM hyleon_timestamp_oracle WHERE id = 1 FOR UPDATE";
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
inline constexpr const char* kTransactionActiveParticipant =
    "SELECT 1 FROM hyleon_transaction_participant p JOIN hyleon_transaction t "
    "ON t.transaction_id = p.transaction_id WHERE p.table_id = $1 "
    "AND p.transaction_id <> $2 AND t.state = 'PREPARED' LIMIT 1";
inline constexpr const char* kTransactionActiveParticipantByTable =
    "SELECT 1 FROM hyleon_transaction_participant p JOIN hyleon_transaction t "
    "ON t.transaction_id = p.transaction_id WHERE p.table_id = $1 "
    "AND t.state = 'PREPARED' LIMIT 1";
inline constexpr const char* kTransactionActiveParticipantInCatalog =
    "SELECT 1 FROM hyleon_transaction_participant p "
    "JOIN hyleon_transaction t ON t.transaction_id = p.transaction_id "
    "JOIN hyleon_table tbl ON tbl.id = p.table_id "
    "JOIN hyleon_schema sc ON sc.id = tbl.schema_id "
    "JOIN hyleon_catalog c ON c.id = sc.catalog_id "
    "WHERE c.name = $1 AND t.state = 'PREPARED' LIMIT 1";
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
inline constexpr const char* kTransactionTableVersionChangedAfterSnapshot =
    "SELECT 1 FROM hyleon_object_version WHERE object_type = 'table' AND object_id = $1 "
    "AND valid_to_tsn <> 0 AND valid_to_tsn > $2 LIMIT 1";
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

}
