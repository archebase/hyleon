-- RESTORE is the inverse of DROP: it takes a tombstone back with the same catalog row, the same
-- location, the whole subtree and the derived objects (statistics, indexes), and it renames the
-- object when the statement says AS. PURGE is the only statement that ends a tombstone.
--
-- Every object this file creates is purged at the end, so a later file on the shared store starts
-- from the state this one found.

CREATE DATABASE rs_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle_restore/rs_lake';

USE rs_lake;

CREATE TABLE rs_lake.public.docs (id BIGINT, note VARCHAR);

INSERT INTO rs_lake.public.docs VALUES (1, 'first'), (2, 'second');

-- ANALYZE answers with the statistics row it wrote. disk_bytes is a file size the platform
-- writes, so the row is written to a scratch file and asserted as positive and consistent with
-- pg_class.disk_bytes instead of being transcribed.
\o /tmp/hyleon-pg-regress/scratch/catalog_lifecycle_restore/analyze.txt
\pset format unaligned
\pset tuples_only on
ANALYZE TABLE rs_lake.public.docs;
\pset tuples_only off
\pset format aligned
\o

SELECT CAST(regexp_extract(content, '\|([0-9]+)\|lance-version', 1) AS BIGINT) > 0 AS bytes_positive,
       CAST(regexp_extract(content, '\|([0-9]+)\|lance-version', 1) AS BIGINT) =
         (SELECT disk_bytes FROM pg_catalog.pg_class WHERE relname = 'docs') AS bytes_match_relbytes
FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle_restore/analyze.txt');

CREATE INDEX docs_idx ON rs_lake.public.docs USING BTREE (id) \g /dev/null

SELECT object_id AS docs_id FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'rs_lake' AND object_name = 'docs' \gset

-- DROP keeps the row, the dataset, the statistics and the index rows, but the display surfaces list
-- live indexes only: the index is tombstoned with the table.
DROP TABLE rs_lake.public.docs;

SELECT object_type, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'rs_lake' ORDER BY object_type, object_name;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle_restore/rs_lake/docs.lance/**');

SELECT count(*) FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'docs';

-- A tombstoned name is not a CREATE's to take: the row the tombstone keeps is the only record of
-- the dataset it left behind.
\set VERBOSITY sqlstate
CREATE TABLE rs_lake.public.docs (id BIGINT, note VARCHAR);
\set VERBOSITY default

-- RESTORE takes the same row back: id, location, statistics and indexes are the ones the drop kept.
RESTORE TABLE rs_lake.public.docs;

SELECT count(*) FROM rs_lake.public.docs;

SELECT (SELECT object_id FROM pg_catalog.pg_relations
        WHERE object_type = 'table' AND catalog_name = 'rs_lake' AND object_name = 'docs') = :docs_id AS same_id;

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'docs');

SELECT indexname FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'docs' ORDER BY indexname;

-- RESTORE ... AS restores the tombstone under a new name and frees the old one.
DROP TABLE rs_lake.public.docs;

RESTORE TABLE rs_lake.public.docs AS docs_copy;

SELECT count(*) FROM rs_lake.public.docs_copy;

SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'rs_lake' AND object_name = 'docs';

-- A name a live table holds is refused: RESTORE does not displace a live object.
\set VERBOSITY sqlstate
RESTORE TABLE rs_lake.public.docs_copy;
\set VERBOSITY default

-- A tombstone that a PURGE ended is not a RESTORE's to take.
DROP TABLE rs_lake.public.docs_copy;

PURGE TABLE rs_lake.public.docs_copy;

\set VERBOSITY sqlstate
RESTORE TABLE rs_lake.public.docs_copy;
\set VERBOSITY default

-- CREATE OR REPLACE is explicit about replacing: it purges what the name holds, tombstone and
-- dataset, and then creates a new table. A plain CREATE after a DROP is refused instead.
CREATE TABLE rs_lake.public.one (id BIGINT);

INSERT INTO rs_lake.public.one VALUES (1);

DROP TABLE rs_lake.public.one;

CREATE OR REPLACE TABLE rs_lake.public.one (id BIGINT);

INSERT INTO rs_lake.public.one VALUES (2);

SELECT sum(id) FROM rs_lake.public.one;

-- A schema is a subtree: DROP tombstones the schema and its tables, RESTORE brings the subtree back.
CREATE SCHEMA rs_lake.archive;

CREATE TABLE rs_lake.archive.a AS SELECT 1::BIGINT AS id;

CREATE TABLE rs_lake.archive.b AS SELECT 2::BIGINT AS id;

SELECT object_id AS archive_id FROM pg_catalog.pg_relations
WHERE object_type = 'schema' AND catalog_name = 'rs_lake' AND object_name = 'archive' \gset

DROP SCHEMA rs_lake.archive;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'rs_lake' ORDER BY object_type, schema_name, object_name;

SELECT count(*) FROM information_schema.schemata
WHERE catalog_name = 'rs_lake' AND schema_name = 'archive';

RESTORE SCHEMA rs_lake.archive;

SELECT count(*) FROM rs_lake.archive.a;

SELECT count(*) FROM rs_lake.archive.b;

SELECT (SELECT object_id FROM pg_catalog.pg_relations
        WHERE object_type = 'schema' AND catalog_name = 'rs_lake' AND object_name = 'archive') = :archive_id AS same_id;

-- RESTORE SCHEMA ... AS renames the schema and leaves the catalog and its tables intact.
DROP SCHEMA rs_lake.archive;

RESTORE SCHEMA rs_lake.archive AS archive_copy;

SELECT count(*) FROM rs_lake.archive_copy.a;

SELECT count(*) FROM information_schema.schemata
WHERE catalog_name = 'rs_lake' AND schema_name = 'archive';

DROP SCHEMA rs_lake.archive_copy;

PURGE SCHEMA rs_lake.archive_copy;

-- A database is the largest subtree: DROP tombstones the catalog and everything below it, RESTORE
-- restores the whole subtree, and PURGE ends it.
CREATE SCHEMA rs_lake.s1;

CREATE TABLE rs_lake.s1.t AS SELECT 9::BIGINT AS id;

USE hyleon;
DROP DATABASE rs_lake;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'rs_lake' ORDER BY object_type, schema_name, object_name;

RESTORE DATABASE rs_lake;

SELECT count(*) FROM rs_lake.public.one;

SELECT count(*) FROM rs_lake.s1.t;

-- RESTORE DATABASE ... AS renames the registration and rewrites the location owner record.
USE hyleon;
DROP DATABASE rs_lake;

RESTORE DATABASE rs_lake AS rs_lake_copy;

SELECT count(*) FROM rs_lake_copy.s1.t;

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'rs_lake';

SELECT content FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle_restore/rs_lake/.hyleon_catalog_owner');

-- A tombstone that is not there is not a RESTORE's to take.
\set VERBOSITY sqlstate
RESTORE DATABASE rs_missing;
\set VERBOSITY default

-- A live name is not a RESTORE ... AS target either: the statement refuses instead of displacing
-- the database that already holds the name.
CREATE DATABASE rs_target LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle_restore/rs_target';

DROP DATABASE rs_lake_copy;

\set VERBOSITY sqlstate
RESTORE DATABASE rs_lake_copy AS rs_target;
\set VERBOSITY default

DROP DATABASE rs_target;

PURGE DATABASE rs_target;

PURGE DATABASE rs_lake_copy;

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'rs_lake';
