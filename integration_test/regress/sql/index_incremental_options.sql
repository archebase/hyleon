-- CREATE INDEX option validation and automatic splitting: max_rows_per_task and
-- max_rows_per_segment split work across tasks/segments, replace and ON matching rules, and
-- invalid mode/option/fragment combinations are refused before committing anything.

CREATE DATABASE inc_opt_db LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_options/inc_opt_db';

COPY (SELECT i::BIGINT AS id, ('v' || i)::VARCHAR AS label FROM range(1, 5) t(i))
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_options/inc_opt_db/events.lance' (FORMAT lance, mode 'overwrite');
COPY (SELECT i::BIGINT AS id, ('v' || i)::VARCHAR AS label FROM range(5, 9) t(i))
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_options/inc_opt_db/events.lance' (FORMAT lance, mode 'append');

CREATE TABLE inc_opt_db.public.events LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_options/inc_opt_db/events.lance';

-- Automatic splitting: rows per task and segment bound how fragments are grouped.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_options/create_split.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id)
  WITH (max_rows_per_task = 2, max_rows_per_segment = 4);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.tasks') AS BIGINT) >= 1 AS tasks_positive,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) >= 1 AS new_segments_positive,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.segments_after') AS BIGINT) >= 1 AS segments_present
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_options/create_split.txt');

-- replace rebuilds the index with a larger segment budget; the definition stays the same.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_options/replace.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id)
  WITH (replace = true, max_rows_per_segment = 8);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.size_bytes') AS BIGINT) >= 0 AS size_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_options/replace.txt');

-- ON matching the existing definition is accepted for append and merge modes.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_options/append_on.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id)
  WITH (mode = 'append', max_rows_per_task = 2, max_rows_per_segment = 4);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_options/append_on.txt');

-- New partial index through append with an explicit fragment query and row limits.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_options/append_partial.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX part_idx ON inc_opt_db.public.events USING BTREE (id)
  WITH (mode = 'append', max_rows_per_task = 2, max_rows_per_segment = 4)
  FROM (SELECT 0::BIGINT AS fragment_id);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.tasks') AS BIGINT) >= 1 AS tasks_positive
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_options/append_partial.txt');

\set VERBOSITY sqlstate
-- Option combination errors.
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id) WITH (mode = 'create') FROM (SELECT 0::BIGINT AS fragment_id);
CREATE INDEX IF NOT EXISTS events_idx WITH (mode = 'append');
CREATE INDEX events_idx WITH (mode = 'append', replace = true);
CREATE INDEX events_idx WITH (mode = 'merge', params = '{}');
CREATE INDEX events_idx WITH (mode = 'retrain', train = false);
CREATE INDEX events_idx WITH (mode = 'merge', max_rows_to_consolidate = 1024);
CREATE INDEX events_idx WITH (mode = 'consolidate', max_rows_to_consolidate = 1024, segments_to_consolidate = ['00000000-0000-0000-0000-000000000000']);
CREATE INDEX events_idx WITH (mode = 'consolidate', max_rows_to_consolidate = 1024, max_rows_per_segment = 1024);
CREATE INDEX events_idx WITH (mode = 'consolidate', max_rows_to_consolidate = 1024, num_indices_to_merge = 2);
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id) WITH (params = '{}', zone_size = 1024);
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id) WITH (mode = 'invalid');
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id) WITH (max_rows_per_task = 0);
CREATE INDEX events_idx ON inc_opt_db.public.events USING BTREE (id) WITH (max_rows_per_segment = -1);
-- Fragment query validation.
CREATE INDEX bad_from_idx ON inc_opt_db.public.events USING BTREE (id) WITH (mode = 'append') FROM (SELECT NULL::BIGINT AS fragment_id);
CREATE INDEX bad_from_idx ON inc_opt_db.public.events USING BTREE (id) WITH (mode = 'append') FROM (SELECT 4294967296::BIGINT AS fragment_id);
CREATE INDEX bad_from_idx ON inc_opt_db.public.events USING BTREE (id) WITH (mode = 'append') FROM (SELECT 99::BIGINT AS fragment_id);
\set VERBOSITY default

USE hyleon;

DROP DATABASE inc_opt_db;

PURGE DATABASE inc_opt_db;
