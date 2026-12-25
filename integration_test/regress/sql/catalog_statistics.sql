-- The statistics a statement writes to the registry, what they describe, and when they stop being
-- served. ANALYZE writes a summary row keyed by the dataset version it read; pg_class exposes the
-- current row's row count, fragment count, bytes and dataset version. ANALYZE does not collect or
-- store column statistics. DROP keeps the rows, RESTORE brings them back, PURGE deletes them.
--
-- pg_catalog is the only display surface: the hyleon_* functions are not part of the contract.

CREATE DATABASE stats_db LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_statistics/stats_db';

USE stats_db;

CREATE TABLE stats_db.public.events (id BIGINT, label VARCHAR);

INSERT INTO stats_db.public.events VALUES (1, 'first'), (2, 'second'), (3, NULL);

-- ANALYZE reads the dataset manifest by default.
ANALYZE TABLE stats_db.public.events \g /dev/null

SELECT reltuples, fragments > 0 AS has_fragments, disk_bytes > 0 AS has_bytes,
       dataset_version LIKE 'lance-version:%' AS has_version
FROM pg_catalog.pg_class
WHERE oid = 'public.events'::regclass;

SELECT row_count = 3 AS mem_wal_row_count,
       fragment_count > 0 AS mem_wal_fragment_count
FROM __hyleon_analyze_table('stats_db', 'public', 'events');

-- ANALYZE does not collect or store column statistics, so pg_stats stays empty.
SELECT count(*) = 0 AS pg_stats_is_empty FROM pg_catalog.pg_stats;

-- Analyzing a table the registry does not know reports that clearly, and DuckDB's column-list form
-- of ANALYZE is not part of the Lance path.
\set VERBOSITY sqlstate
SELECT * FROM pg_catalog.pg_stats WHERE tablename = 'missing';
ANALYZE TABLE stats_db.public.missing;
ANALYZE TABLE stats_db.public.events (id);
\set VERBOSITY default

-- The statement keywords are case insensitive, and re-analyzing the same version updates the row it
-- already has.
analyze table stats_db.public.events \g /dev/null

-- DML moves the dataset to a new version, so the statistics stop describing what the table reads.
INSERT INTO stats_db.public.events VALUES (4, 'fourth');

SELECT reltuples IS NULL AS stale_statistics_not_served
FROM pg_catalog.pg_class
WHERE oid = 'public.events'::regclass;

ANALYZE TABLE stats_db.public.events \g /dev/null

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = 'public.events'::regclass;

-- A two part name resolves the way the planner resolves it: the schema when one exists, otherwise
-- the catalog of that name together with that catalog's default schema.
ANALYZE TABLE public.events \g /dev/null

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = 'public.events'::regclass;

ANALYZE TABLE stats_db.events \g /dev/null

-- DROP keeps the statistics rows: a restored table serves the statistics of the version it was
-- dropped at.
ANALYZE TABLE stats_db.public.events \g /dev/null

DROP TABLE stats_db.public.events;

SELECT state FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'stats_db' AND schema_name = 'public'
  AND object_name = 'events' AND state = 'dropped';

RESTORE TABLE stats_db.public.events;

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = 'public.events'::regclass;

-- PURGE ends the rows and the statistics with them.
DROP TABLE stats_db.public.events;

PURGE TABLE stats_db.public.events;

SELECT count(*) FROM pg_catalog.pg_class WHERE relname = 'events';

-- CREATE OR REPLACE is an explicit replacement: the statistics of the replaced table do not carry
-- over to the new one.
CREATE TABLE stats_db.public.replaced (id BIGINT);

INSERT INTO stats_db.public.replaced VALUES (1), (2);

ANALYZE TABLE stats_db.public.replaced \g /dev/null

CREATE OR REPLACE TABLE stats_db.public.replaced (id BIGINT);

SELECT reltuples IS NULL AS replacement_has_no_statistics
FROM pg_catalog.pg_class
WHERE oid = 'public.replaced'::regclass;

-- A dataset whose manifest directory was written out of band cannot be read, and the statistics are
-- not served as if the table still had them. The failure names the crate source file, so only the
-- SQLSTATE is pinned.
COPY (SELECT 'corrupt'::VARCHAR AS garbage)
TO '/tmp/hyleon-pg-regress/scratch/catalog_statistics/stats_db/broken.lance/_versions/1.manifest' (FORMAT csv, header false);

CREATE TABLE stats_db.public.broken LOCATION 'broken.lance';

ANALYZE TABLE stats_db.public.broken;

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = 'public.broken'::regclass;

\set VERBOSITY sqlstate
SELECT * FROM stats_db.public.broken;
\set VERBOSITY default

USE hyleon;

DROP DATABASE stats_db;

PURGE DATABASE stats_db;
