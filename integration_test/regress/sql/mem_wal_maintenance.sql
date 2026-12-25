-- MemWAL maintenance: unified OPTIMIZE stages, options, metrics, VACUUM generation cleanup

CREATE DATABASE mw_maint LOCATION '/tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/mw_maint';

USE mw_maint;

CREATE TABLE mw_maint.public.events (id BIGINT PRIMARY KEY, label VARCHAR);

INSERT INTO mw_maint.public.events SELECT i::BIGINT, 'a'::VARCHAR FROM range(0, 3) t(i);
INSERT INTO mw_maint.public.events SELECT i::BIGINT, 'b'::VARCHAR FROM range(3, 6) t(i);
INSERT INTO mw_maint.public.events SELECT i::BIGINT, 'c'::VARCHAR FROM range(6, 9) t(i);

CREATE INDEX events_id_idx ON mw_maint.public.events USING BTREE (id) \g /dev/null

SELECT rows_indexed = 9 AS mem_wal_rows_indexed
FROM pg_catalog.pg_index
WHERE indrelid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'events');

INSERT INTO mw_maint.public.events VALUES (9, 'c');

\o /tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE mw_maint.public.events;
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/mw_maint/events.lance' AS target_is_dataset,
       json_extract(split_part(rtrim(content), '|', 3), '$.mem_wal_compaction.num_inserted_rows') IS NOT NULL AS has_mem_wal_metrics,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative,
       json_extract(split_part(rtrim(content), '|', 3), '$.index_maintenance') IS NULL AS no_index_metrics
FROM read_text('/tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize.txt');

SELECT id, label FROM mw_maint.public.events ORDER BY id;

\o /tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize_again.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE mw_maint.public.events;
\pset tuples_only off
\pset format aligned
\o

SELECT json_extract(split_part(rtrim(content), '|', 3), '$.mem_wal_compaction') IS NULL AS no_more_mem_wal_work,
       json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction') IS NOT NULL AS fragment_stage_present
FROM read_text('/tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize_again.txt');

INSERT INTO mw_maint.public.events SELECT i::BIGINT, 'd'::VARCHAR FROM range(9, 12) t(i);
INSERT INTO mw_maint.public.events SELECT i::BIGINT, 'e'::VARCHAR FROM range(12, 15) t(i);

\o /tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize_limited.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE mw_maint.public.events WITH (max_mem_wal_generations = 1, index_maintenance = false);
\pset tuples_only off
\pset format aligned
\o

SELECT json_extract(split_part(rtrim(content), '|', 3), '$.mem_wal_compaction.num_inserted_rows') IS NOT NULL AS limited_stage_ran,
       json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction') IS NOT NULL AS fragment_stage_present
FROM read_text('/tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize_limited.txt');

SELECT count(*) AS rows_after_limited FROM mw_maint.public.events;

\o /tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize_off.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE mw_maint.public.events WITH (mem_wal_compaction = false, index_maintenance = false);
\pset tuples_only off
\pset format aligned
\o

SELECT json_extract(split_part(rtrim(content), '|', 3), '$.mem_wal_compaction') IS NULL AS mem_wal_stage_skipped,
       json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction') IS NOT NULL AS fragment_stage_present
FROM read_text('/tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/optimize_off.txt');

\o /tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM TABLE mw_maint.public.events WITH (older_than_seconds = 0, delete_unverified = false, error_if_tagged_old_versions = true, retain_n_versions = 1);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/mw_maint/events.lance' AS target_is_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.mem_wal_generations_removed') AS BIGINT) >= 0 AS generations_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.old_versions') AS BIGINT) >= 0 AS old_versions_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/mem_wal_maintenance/vacuum.txt');

SELECT id, label FROM mw_maint.public.events ORDER BY id;

\set VERBOSITY sqlstate
OPTIMIZE TABLE mw_maint.public.events WITH (unknown_key = 1);
VACUUM TABLE mw_maint.public.events WITH (target_rows_per_fragment = 1024);
OPTIMIZE TABLE mw_maint.public.events WITH (index_mode = 'merge', num_indices_to_merge = 0);
\set VERBOSITY default

USE hyleon;
DROP DATABASE mw_maint;
PURGE DATABASE mw_maint;
