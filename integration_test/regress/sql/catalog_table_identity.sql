-- A table is the row the registry records for it, and its dataset is where that row says. Rename,
-- move and swap change the row and never move data; DROP is a tombstone that keeps id, location and
-- the derived objects; RESTORE takes them back.
--
-- Ids are handed out by the store, so no statement prints a raw id: comparisons are done in queries.
-- Locations are asserted with LIKE on the recorded value, because /tmp spells differently on macOS
-- and on the CI image.

CREATE DATABASE idn_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake';

USE idn_lake;

-- CREATE TABLE records the location it wrote the dataset to, relative to the catalog location, so
-- the registration survives the catalog being attached from another directory.
CREATE TABLE idn_lake.public.kept AS SELECT * FROM (VALUES (1), (2), (3)) v (id);

SELECT object_type, schema_name, object_name, state, location
FROM pg_catalog.pg_relations
WHERE catalog_name = 'idn_lake' ORDER BY object_type, schema_name, object_name;

-- A dataset nobody registered is not a table, even though it sits below the catalog location: the
-- directory layout stopped being the answer to "does this table exist".
COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake/public/stray.lance' (FORMAT lance, mode 'overwrite');

\set VERBOSITY sqlstate
SELECT count(*) FROM idn_lake.public.stray;
\set VERBOSITY default

-- CREATE TABLE ... LOCATION records a dataset that is already there: registering moves no data.
CREATE TABLE idn_lake.public.stray LOCATION 'public/stray.lance';

SELECT count(*) FROM idn_lake.public.stray;

-- A rename changes the name in the row and nothing else: the id and the location stay, so no data
-- moves.
SELECT object_id AS kept_id FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'idn_lake' AND object_name = 'kept' \gset

ALTER TABLE idn_lake.public.kept RENAME TO renamed;

SELECT (SELECT object_id FROM pg_catalog.pg_relations
        WHERE object_type = 'table' AND catalog_name = 'idn_lake' AND object_name = 'renamed') = :kept_id AS same_id;

SELECT location FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'idn_lake' AND object_name = 'renamed';

\set VERBOSITY sqlstate
SELECT count(*) FROM idn_lake.public.kept;
\set VERBOSITY default

-- SET SCHEMA moves the row to another schema. The location does not follow the move: it was fixed
-- when the table was created.
CREATE SCHEMA idn_lake.staging;

ALTER TABLE idn_lake.public.renamed SET SCHEMA idn_lake.staging;

SELECT schema_name, location FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'idn_lake' AND object_name = 'renamed';

-- Moving the dataset is a copy followed by a switch of the row, not a row update, so the statement
-- says so instead of reading as a syntax error.
\set VERBOSITY sqlstate
ALTER TABLE idn_lake.staging.renamed SET LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake/elsewhere.lance';
\set VERBOSITY default

-- DROP TABLE writes a tombstone and keeps the dataset and the statistics.
-- ANALYZE answers with the statistics row it wrote. disk_bytes is a file size the platform
-- writes, so the row is written to a scratch file and asserted as positive and consistent with
-- pg_class.disk_bytes instead of being transcribed.
\o /tmp/hyleon-pg-regress/scratch/catalog_table_identity/analyze.txt
\pset format unaligned
\pset tuples_only on
ANALYZE TABLE idn_lake.staging.renamed;
\pset tuples_only off
\pset format aligned
\o

SELECT CAST(regexp_extract(content, '\|([0-9]+)\|lance-version', 1) AS BIGINT) > 0 AS bytes_positive,
       CAST(regexp_extract(content, '\|([0-9]+)\|lance-version', 1) AS BIGINT) =
         (SELECT disk_bytes FROM pg_catalog.pg_class WHERE relname = 'renamed') AS bytes_match_relbytes
FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_table_identity/analyze.txt');

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'renamed');

DROP TABLE idn_lake.staging.renamed;

\set VERBOSITY sqlstate
SELECT count(*) FROM idn_lake.staging.renamed;
\set VERBOSITY default

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake/kept.lance/**');

-- RESTORE takes the tombstone back at the same id and location, and the statistics collected for
-- the table come back with it, because they are keyed by the id.
RESTORE TABLE idn_lake.staging.renamed;

SELECT count(*) FROM idn_lake.staging.renamed;

SELECT (SELECT object_id FROM pg_catalog.pg_relations
        WHERE object_type = 'table' AND catalog_name = 'idn_lake' AND object_name = 'renamed') = :kept_id AS same_id;

SELECT reltuples FROM pg_catalog.pg_class
WHERE oid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'renamed');

-- A name a live table holds is refused: RESTORE brings back a dropped table, it does not displace
-- one.
\set VERBOSITY sqlstate
RESTORE TABLE idn_lake.staging.renamed;
\set VERBOSITY default

-- A statement may name the location a table records, and the row keeps it as it was given.
CREATE TABLE idn_lake.public.placed (id BIGINT) LOCATION 'custom/placed.lance';

SELECT location FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'idn_lake' AND object_name = 'placed';

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake/custom/placed.lance/**');

-- A read only catalog reads somebody else's data: it keeps no rows, so nothing can be registered in
-- it and no table of it can be renamed.
CREATE DATABASE idn_readonly LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake' WITH (READ_ONLY = true);

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'idn_readonly';

CREATE TABLE idn_readonly.public.placed LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake/public/placed.lance';

ALTER TABLE idn_readonly.custom.placed RENAME TO other;

ALTER TABLE idn_readonly.custom.placed SET SCHEMA public;

-- A directory namespace names its datasets by path: it has no row to rename, so it says so instead
-- of reporting a generic "not implemented".
COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/plain/report.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/plain' AS idn_plain (TYPE LANCE);

ALTER TABLE idn_plain.public.report RENAME TO other;

-- Directory namespace tables have no registry row: pg_relations names only lifecycle objects.
SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'idn_plain';

-- A read-only catalog is the set of datasets that were there when it was attached: one that appears
-- afterwards is not a table until the catalog is attached again.
COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/catalog_table_identity/lake/late.lance' (FORMAT lance, mode 'overwrite');

\set VERBOSITY sqlstate
SELECT count(*) FROM idn_readonly.public.late;
\set VERBOSITY default

-- The registrations this file made go with it.
USE hyleon;
DROP DATABASE idn_readonly;

PURGE DATABASE idn_readonly;

DETACH idn_plain;

DROP DATABASE idn_lake;

PURGE DATABASE idn_lake;
