-- Coverage views, partial indexes, append FROM and manifest synchronization:
-- pg_catalog.hyleon_table lists the current fragment snapshot, pg_catalog.hyleon_index lists
-- covered and uncovered fragments, and partial coverage counts only covered rows in rows_indexed.
-- Dataset versions, sizes and fragment ids are recorded by capturing CREATE INDEX output where
-- values vary; the view checks assert relationships instead of absolute byte counts.

CREATE DATABASE inc_view_db LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_views/inc_view_db';

-- Build a three-fragment dataset before registering it as a table.
COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS label UNION ALL SELECT 2, 'b')
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_views/inc_view_db/events.lance' (FORMAT lance, mode 'overwrite');
COPY (SELECT 3::BIGINT AS id, 'c'::VARCHAR AS label UNION ALL SELECT 4, 'd')
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_views/inc_view_db/events.lance' (FORMAT lance, mode 'append');
COPY (SELECT 5::BIGINT AS id, 'e'::VARCHAR AS label UNION ALL SELECT 6, 'f')
  TO '/tmp/hyleon-pg-regress/scratch/index_incremental_views/inc_view_db/events.lance' (FORMAT lance, mode 'append');

CREATE TABLE inc_view_db.public.events LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_views/inc_view_db/events.lance';

SELECT count(*) FROM inc_view_db.public.events;

-- First partial index: append mode creates the index and covers only fragment 0. The result
-- carries Mode, Target and MetricsJSON.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_views/create_partial.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx ON inc_view_db.public.events USING BTREE (id)
  WITH (mode = 'append', max_rows_per_segment = 4)
  FROM (SELECT 0::BIGINT AS fragment_id);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/inc_view_db/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       json_extract(split_part(rtrim(content), '|', 3), '$.requested_fragments') IS NOT NULL AS has_requested_fragments,
       json_extract(split_part(rtrim(content), '|', 3), '$.added_fragments') IS NOT NULL AS has_added_fragments,
       json_extract(split_part(rtrim(content), '|', 3), '$.skipped_fragments') IS NOT NULL AS has_skipped_fragments,
       json_extract(split_part(rtrim(content), '|', 3), '$.tasks') IS NOT NULL AS has_tasks,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) >= 0 AS new_segments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_views/create_partial.txt');

-- The table fragment snapshot lists all three fragments of the current dataset version.
SELECT schema_name, table_name, dataset_version > 0 AS has_version,
       location LIKE '%/inc_view_db/events.lance' AS location_is_the_dataset,
       len(fragments) AS fragment_count
FROM pg_catalog.hyleon_table
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events';

SELECT unnest(fragments) AS fragment_id
FROM pg_catalog.hyleon_table
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events'
ORDER BY fragment_id;

-- The partial index covers fragment 0 only; rows_indexed counts only its active rows.
SELECT index_name, dataset_version > 0 AS has_version,
       len(covered_fragments) AS covered_count, len(uncovered_fragments) AS uncovered_count,
       rows_indexed, size_bytes >= 0 AS size_nonnegative
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events'
ORDER BY index_name;

SELECT unnest(covered_fragments) AS fragment_id
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events' AND index_name = 'events_idx'
ORDER BY fragment_id;

SELECT unnest(uncovered_fragments) AS fragment_id
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events' AND index_name = 'events_idx'
ORDER BY fragment_id;

-- Append the uncovered fragments chosen from the view, with automatic task and segment splits.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_views/append_from_view.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx
  WITH (mode = 'append', max_rows_per_task = 2, max_rows_per_segment = 2)
  FROM (
    SELECT unnest(uncovered_fragments) AS fragment_id
    FROM pg_catalog.hyleon_index
    WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events' AND index_name = 'events_idx'
    ORDER BY fragment_id
  );
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/inc_view_db/events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.tasks') AS BIGINT) >= 1 AS tasks_positive,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) >= 1 AS new_segments_positive
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_views/append_from_view.txt');

SELECT index_name, len(covered_fragments) AS covered_count, len(uncovered_fragments) AS uncovered_count,
       rows_indexed
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events'
ORDER BY index_name;

-- A write commits a new version: the table snapshot gains a fragment and the index reports it
-- as uncovered while rows_indexed still counts only covered rows.
INSERT INTO inc_view_db.public.events VALUES (7, 'g');

SELECT len(fragments) AS fragment_count
FROM pg_catalog.hyleon_table
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events';

SELECT len(covered_fragments) AS covered_count, len(uncovered_fragments) AS uncovered_count,
       rows_indexed
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events' AND index_name = 'events_idx';

-- Append without FROM processes every uncovered fragment and refreshes rows_indexed.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_views/append_uncovered.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx WITH (mode = 'append');
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS rows_indexed,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_views/append_uncovered.txt');

SELECT len(covered_fragments) AS covered_count, len(uncovered_fragments) AS uncovered_count,
       rows_indexed
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_view_db' AND schema_name = 'public' AND table_name = 'events' AND index_name = 'events_idx';

-- An empty fragment query on an existing index is a no-op; on a new index it errors.
\o /tmp/hyleon-pg-regress/scratch/index_incremental_views/append_empty.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX events_idx WITH (mode = 'append') FROM (SELECT 0::BIGINT AS fragment_id WHERE false);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.created') AS created,
       json_type(split_part(rtrim(content), '|', 3), '$.requested_fragments') AS requested_type,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.requested_fragments') AS requested,
       json_type(split_part(rtrim(content), '|', 3), '$.added_fragments') AS added_type,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.added_fragments') AS added,
       json_type(split_part(rtrim(content), '|', 3), '$.skipped_fragments') AS skipped_type,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.skipped_fragments') AS skipped,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.tasks') AS BIGINT) AS tasks,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.new_segments') AS BIGINT) AS new_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.removed_segments') AS BIGINT) AS removed_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) > 0 AS has_rows,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.segments_before') AS BIGINT) =
         CAST(json_extract(split_part(rtrim(content), '|', 3), '$.segments_after') AS BIGINT) AS same_segments,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.dataset_version_before') AS BIGINT) =
         CAST(json_extract(split_part(rtrim(content), '|', 3), '$.dataset_version_after') AS BIGINT) AS same_version
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_views/append_empty.txt');

\set VERBOSITY sqlstate
CREATE INDEX new_partial_idx ON inc_view_db.public.events USING BTREE (id)
  WITH (mode = 'append') FROM (SELECT 0::BIGINT AS fragment_id WHERE false);
\set VERBOSITY default

USE hyleon;

DROP DATABASE inc_view_db;

PURGE DATABASE inc_view_db;
