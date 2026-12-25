-- Internal maintenance functions return structured metrics JSON. They name a dataset path; the
-- index they maintain is a catalog object of a registry-backed table, and its public maintenance
-- path is CREATE INDEX ... WITH (mode = ...). The byte counters move by a few bytes between runs,
-- so only operation, target, mode and non-negative counters are asserted.

CREATE DATABASE mi_db LOCATION '/tmp/hyleon-pg-regress/scratch/maintenance_internal_metrics/mi_db';

CREATE TABLE mi_db.public.t AS SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance';

CREATE INDEX id_btree ON mi_db.public.t USING BTREE (id) \g /dev/null

SELECT Operation,
       Target LIKE '%/mi_db/t.lance' AS target_is_the_dataset,
       CAST(json_extract(MetricsJSON, '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative,
       CAST(json_extract(MetricsJSON, '$.fragment_compaction.files_removed') AS BIGINT) >= 0 AS files_nonnegative
FROM __lance_compact_files(
  '/tmp/hyleon-pg-regress/scratch/maintenance_internal_metrics/mi_db/t.lance',
  '{"target_rows_per_fragment": 1024}'
);

SELECT Operation,
       Target LIKE '%/mi_db/t.lance' AS target_is_the_dataset,
       CAST(json_extract(MetricsJSON, '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(MetricsJSON, '$.old_versions') AS BIGINT) AS old_versions
FROM __lance_cleanup_old_versions(
  '/tmp/hyleon-pg-regress/scratch/maintenance_internal_metrics/mi_db/t.lance',
  '{"older_than_seconds":0,"delete_unverified":false,"error_if_tagged_old_versions":true}'
);

-- The public index maintenance statement returns Mode, Target and MetricsJSON.
\o /tmp/hyleon-pg-regress/scratch/maintenance_internal_metrics/index_append.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX id_btree WITH (mode = 'append');
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/mi_db/t.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.tasks') AS BIGINT) >= 0 AS tasks_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) >= 0 AS new_segments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_internal_metrics/index_append.txt');

DROP DATABASE mi_db;

PURGE DATABASE mi_db;
