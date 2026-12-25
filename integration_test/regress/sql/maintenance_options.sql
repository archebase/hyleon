-- Maintenance options, metrics, and error semantics for the statements: OPTIMIZE compacts,
-- VACUUM reclaims, CREATE INDEX modes organize a catalog index. The byte counters in the metrics
-- JSON move by a few bytes between runs, so each answer is captured and asserted by operation,
-- target and non-negative counters instead of the whole JSON.

CREATE DATABASE maint_opt LOCATION '/tmp/hyleon-pg-regress/scratch/maintenance_options/maint_opt';

CREATE TABLE maint_opt.public.events (id BIGINT, label VARCHAR);

INSERT INTO maint_opt.public.events VALUES (1, 'a'), (2, 'b'), (3, 'c');

\o /tmp/hyleon-pg-regress/scratch/maintenance_options/optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE maint_opt.public.events WITH (
  target_rows_per_fragment = 1024,
  materialize_deletions = true,
  materialize_deletions_threshold = 0.1,
  num_threads = 1,
  batch_size = 256,
  defer_index_remap = false
);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/maint_opt/events.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.files_removed') AS BIGINT) >= 0 AS files_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_options/optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_options/vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM TABLE maint_opt.public.events WITH (
  older_than_seconds = 0,
  delete_unverified = false,
  error_if_tagged_old_versions = true,
  retain_n_versions = 1
);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/maint_opt/events.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.old_versions') AS BIGINT) AS old_versions
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_options/vacuum.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_options/index_create.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX id_idx_opt ON maint_opt.public.events USING BTREE (id);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/maint_opt/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_options/index_create.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_options/index_append.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX id_idx_opt WITH (mode = 'append');
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/maint_opt/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       json_extract(split_part(rtrim(content), '|', 3), '$.requested_fragments') IS NOT NULL AS has_requested_fragments,
       json_extract(split_part(rtrim(content), '|', 3), '$.added_fragments') IS NOT NULL AS has_added_fragments,
       json_extract(split_part(rtrim(content), '|', 3), '$.skipped_fragments') IS NOT NULL AS has_skipped_fragments,
       json_extract(split_part(rtrim(content), '|', 3), '$.tasks') IS NOT NULL AS has_tasks,
       json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') IS NOT NULL AS has_new_segments
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_options/index_append.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_options/index_merge.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX id_idx_opt WITH (mode = 'merge', num_indices_to_merge = 1);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/maint_opt/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.num_indices_to_merge') AS BIGINT) AS num_indices_to_merge,
       json_extract(split_part(rtrim(content), '|', 3), '$.removed_segments') IS NOT NULL AS has_removed_segments
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_options/index_merge.txt');

-- A key that belongs to another statement is refused, so the options of the statements are
-- not interchangeable. CREATE INDEX option errors are SQLSTATE 42804 and missing indexes 42704.
\set VERBOSITY sqlstate
OPTIMIZE TABLE maint_opt.public.events WITH (unknown_key = 1);
VACUUM TABLE maint_opt.public.events WITH (retain_n_versions = 0);
VACUUM TABLE maint_opt.public.events WITH (older_than_seconds = -1);
OPTIMIZE TABLE maint_opt.public.events WITH (older_than_seconds = 0);
VACUUM TABLE maint_opt.public.events WITH (target_rows_per_fragment = 1024);
CREATE INDEX id_idx_opt WITH (mode = 'invalid');
CREATE INDEX id_idx_opt WITH (mode = 'append', num_indices_to_merge = 2);
CREATE INDEX id_idx_opt WITH (mode = 'merge', num_indices_to_merge = 0);
CREATE INDEX id_idx_opt WITH (mode = 'retrain', num_indices_to_merge = 2);
CREATE INDEX id_idx_missing WITH (mode = 'merge');
\set VERBOSITY default

DROP DATABASE maint_opt;

PURGE DATABASE maint_opt;
