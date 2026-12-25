-- CREATE INDEX modes and the unified Mode/Target/MetricsJSON result: create, append, merge,
-- retrain and consolidate, plus scalar-mode refusals and missing-index errors.

CREATE DATABASE inc_modes_db LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_modes/inc_modes_db';

COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS label UNION ALL SELECT 2, 'b')
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_modes/inc_modes_db/events.lance' (FORMAT lance, mode 'overwrite');
COPY (SELECT 3::BIGINT AS id, 'c'::VARCHAR AS label UNION ALL SELECT 4, 'd')
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_modes/inc_modes_db/events.lance' (FORMAT lance, mode 'append');
COPY (SELECT 5::BIGINT AS id, 'e'::VARCHAR AS label UNION ALL SELECT 6, 'f')
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_modes/inc_modes_db/events.lance' (FORMAT lance, mode 'append');

CREATE TABLE inc_modes_db.public.events LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_modes/inc_modes_db/events.lance';

-- Default mode is create; result columns are Mode, Target and MetricsJSON.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_modes/create.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx ON inc_modes_db.public.events USING BTREE (id)
  WITH (max_rows_per_task = 2, max_rows_per_segment = 2);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/inc_modes_db/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.segments_after') AS BIGINT) >= 1 AS has_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.size_bytes') AS BIGINT) >= 0 AS size_nonnegative,
       json_extract(split_part(rtrim(content), '|', 3), '$.dataset_version_before') IS NOT NULL AS has_version_before,
       json_extract(split_part(rtrim(content), '|', 3), '$.dataset_version_after') IS NOT NULL AS has_version_after
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_modes/create.txt');

-- IF NOT EXISTS on an existing index is a no-op that still returns the three columns.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_modes/if_not_exists.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX IF NOT EXISTS events_idx ON inc_modes_db.public.events USING BTREE (id);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.created') AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.tasks') AS BIGINT) AS tasks,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) AS new_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.removed_segments') AS BIGINT) AS removed_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.segments_before') AS BIGINT) =
         CAST(json_extract(split_part(rtrim(content), '|', 3), '$.segments_after') AS BIGINT) AS same_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.dataset_version_before') AS BIGINT) =
         CAST(json_extract(split_part(rtrim(content), '|', 3), '$.dataset_version_after') AS BIGINT) AS same_version
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_modes/if_not_exists.txt');

-- Merge combines existing segments and reports the merge count in MetricsJSON.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_modes/merge.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx WITH (mode = 'merge', num_indices_to_merge = 2, max_rows_per_task = 2);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/inc_modes_db/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.num_indices_to_merge') AS BIGINT) AS num_indices_to_merge,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       json_extract(split_part(rtrim(content), '|', 3), '$.removed_segments') IS NOT NULL AS has_removed_segments
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_modes/merge.txt');

-- Vector index for retrain and consolidate; vector modes need vector index types.
CREATE TABLE inc_modes_db.public.vectors (id BIGINT, embedding FLOAT[4]);

INSERT INTO inc_modes_db.public.vectors
  SELECT i::BIGINT, [ (i % 7)::FLOAT, (i % 11)::FLOAT, (i % 13)::FLOAT, (i % 17)::FLOAT ]::FLOAT[4]
  FROM range(1, 301) t(i);

\o /tmp/hyleon-pg-regress/scratch/index_incremental_modes/vector_create.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX vectors_idx ON inc_modes_db.public.vectors USING IVF_FLAT (embedding)
  WITH (num_partitions = 1, metric_type = 'l2');
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_modes/vector_create.txt');

\o /tmp/hyleon-pg-regress/scratch/index_incremental_modes/retrain.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX vectors_idx WITH (mode = 'retrain');
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) >= 0 AS new_segments_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.removed_segments') AS BIGINT) >= 0 AS removed_segments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_modes/retrain.txt');

\o /tmp/hyleon-pg-regress/scratch/index_incremental_modes/consolidate.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX vectors_idx WITH (mode = 'consolidate', max_rows_to_consolidate = 1048576);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_modes/consolidate.txt');

-- Scalar indexes reject retrain and consolidate; missing indexes and mismatched definitions
-- are refused before any work is committed.
\set VERBOSITY sqlstate
CREATE INDEX events_idx WITH (mode = 'retrain');
CREATE INDEX events_idx WITH (mode = 'consolidate', max_rows_to_consolidate = 1024);
CREATE INDEX missing_idx WITH (mode = 'merge');
CREATE INDEX events_idx ON inc_modes_db.public.events USING BTREE (label) WITH (mode = 'append');
\set VERBOSITY default

USE hyleon;

DROP DATABASE inc_modes_db;

PURGE DATABASE inc_modes_db;
