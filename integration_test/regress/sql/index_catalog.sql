-- An index is a first-class catalog object: CREATE INDEX writes an hyleon_index row, DROP INDEX
-- names the index only (there is no ON target), pg_index/pg_indexes/SHOW INDEXES read the rows, and
-- a dropped table keeps its index rows tombstoned until RESTORE or PURGE ends them; the index
-- surfaces list live indexes only.
--
-- Every CREATE INDEX mode returns Mode, Target and MetricsJSON; checks capture the result and
-- assert its columns and fields because dataset versions and sizes vary between runs.
--
-- Ids are handed out by the store, so only their presence and relations are asserted.

CREATE DATABASE idx_db LOCATION '/tmp/hyleon-pg-regress/scratch/index_catalog/idx_db';

USE idx_db;

CREATE TABLE idx_db.public.idx_events (id BIGINT, label VARCHAR);

INSERT INTO idx_db.public.idx_events VALUES (1, 'a'), (2, 'b');

\o /tmp/hyleon-pg-regress/scratch/index_catalog/create_result.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX idx_events_id_idx ON idx_db.public.idx_events USING BTREE (id);
\pset tuples_only off
\pset format aligned
\o

-- The three result columns are Mode, Target and MetricsJSON; Mode mirrors the request and the
-- metrics carry the common fields.
SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/idx_db/idx_events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.created') AS BOOLEAN) AS created,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.rows_indexed') AS BIGINT) AS rows_indexed,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.size_bytes') AS BIGINT) >= 0 AS size_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_catalog/create_result.txt');

-- The index is a row in pg_index with the table's oid, its type, columns and size, and it appears
-- in the pg_indexes text view.
SELECT indexrelid > 0 AS has_oid, indisunique, indisprimary, index_type, columns,
       rows_indexed > 0 AS has_rows, size_bytes > 0 AS has_size
FROM pg_catalog.pg_index
WHERE indrelid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'idx_events')
ORDER BY indexrelid;

SELECT indexname, indexdef LIKE 'CREATE INDEX%' AS has_definition
FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'idx_events' ORDER BY indexname;

SHOW INDEXES FROM idx_db.public.idx_events;

-- Index names are unique across the registry: a second table cannot take the same name.
CREATE TABLE idx_db.public.idx_other (id BIGINT);

\set VERBOSITY sqlstate
CREATE INDEX idx_events_id_idx ON idx_db.public.idx_other USING BTREE (id);
\set VERBOSITY default

-- UNIQUE is not a Lance index property and multi-column indexes are not supported; both say so.
\set VERBOSITY sqlstate
CREATE UNIQUE INDEX idx_events_unique ON idx_db.public.idx_events USING BTREE (id);
CREATE INDEX idx_events_multi ON idx_db.public.idx_events USING BTREE (id, label);
\set VERBOSITY default

-- IF NOT EXISTS is idempotent for an index name that exists; its output is suppressed here because
-- its metrics depend on the existing definition.
CREATE INDEX IF NOT EXISTS idx_events_id_idx ON idx_db.public.idx_events USING BTREE (id) \g /dev/null

-- CREATE INDEX maintenance modes name the index only and return the same three result columns.
\o /tmp/hyleon-pg-regress/scratch/index_catalog/index_append.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX idx_events_id_idx WITH (mode = 'append');
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/idx_db/idx_events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.index_name') AS index_name,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_catalog/index_append.txt');

\o /tmp/hyleon-pg-regress/scratch/index_catalog/index_merge.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX idx_events_id_idx WITH (mode = 'merge', num_indices_to_merge = 1);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       split_part(rtrim(content), '|', 2) LIKE '%/idx_db/idx_events.lance' AS target_is_the_dataset,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.mode') AS metrics_mode,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.num_indices_to_merge') AS BIGINT) AS num_indices_to_merge
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_catalog/index_merge.txt');

-- DROP INDEX names the index only and removes its row.
DROP INDEX idx_events_id_idx;

SELECT count(*) FROM pg_catalog.pg_index
WHERE indrelid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'idx_events');

DROP INDEX idx_events_id_idx;

-- USING is optional: the default index type is BTREE.
CREATE INDEX idx_events_default_idx ON idx_db.public.idx_events (id) \g /dev/null

SHOW INDEXES FROM idx_db.public.idx_events;

-- IF EXISTS is the form a client uses when the index may be gone already.
DROP INDEX IF EXISTS idx_events_missing;

DROP INDEX IF EXISTS idx_events_default_idx;

-- DROP TABLE tombstones the table and its index rows; the index surfaces list live indexes only.
-- RESTORE brings the index back, PURGE removes the rows for good.
CREATE INDEX idx_events_id_idx ON idx_db.public.idx_events USING BTREE (id) \g /dev/null

DROP TABLE idx_db.public.idx_events;

SELECT count(*) FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'idx_events';

RESTORE TABLE idx_db.public.idx_events;

SELECT indexname FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'idx_events' ORDER BY indexname;

DROP TABLE idx_db.public.idx_events;

PURGE TABLE idx_db.public.idx_events;

SELECT count(*) FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'idx_events';

USE hyleon;
DROP DATABASE idx_db;

PURGE DATABASE idx_db;
