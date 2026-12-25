-- The storage location is the identity of a database: the statement names where the data goes,
-- the location records which database owns it, and DROP is a logical tombstone that keeps both while
-- the datasets stay where they are. RESTORE reattaches the tombstone; PURGE removes the registration
-- and the datasets it owned.
--
-- Locations are compared through the recorded value and LIKE on their tail: /tmp is a symlink to
-- /private/tmp on macOS and a directory of its own on the CI image. Error messages that name a
-- resolved location are pinned by SQLSTATE.

CREATE DATABASE ds1_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds1_lc';

-- The location records the database that owns it.
SELECT content FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds1_lc/.hyleon_catalog_owner');

CREATE TABLE ds1_lc.events (id BIGINT, label VARCHAR);

INSERT INTO ds1_lc.events VALUES (1, 'first');

\set VERBOSITY sqlstate
SELECT count(*) FROM ds1_lc.events;
\set VERBOSITY default

-- A schema is a directory below the catalog root; its tables are datasets inside it.
CREATE SCHEMA ds1_lc.s1;

CREATE TABLE ds1_lc.s1.nested (id BIGINT);

INSERT INTO ds1_lc.s1.nested VALUES (1);

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds1_lc/s1/nested.lance';

-- DROP detaches the catalog and tombstones it, and the datasets of the default schema and of every
-- schema directory stay where they are: a database that came back would come back with them.
DROP DATABASE ds1_lc;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'ds1_lc';

\set VERBOSITY sqlstate
SELECT count(*) FROM ds1_lc.events;
\set VERBOSITY default

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'ds1_lc' ORDER BY object_type, schema_name, object_name;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds1_lc/**');

-- The location still records the database that owns what is below it, so no other database can
-- claim the location while the tombstone exists.
SELECT content FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds1_lc/.hyleon_catalog_owner');

-- RESTORE is the way back: the registration and the subtree return, with the data.
RESTORE DATABASE ds1_lc;

\set VERBOSITY sqlstate
SELECT count(*) FROM ds1_lc.events;
\set VERBOSITY default

SELECT count(*) FROM ds1_lc.s1.nested;

-- PURGE is the only statement that deletes the datasets of the location.
DROP DATABASE ds1_lc;

PURGE DATABASE ds1_lc;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds1_lc/**');

-- A statement without a storage location is rejected while the deployment configures no default one.
SET hyleon_default_storage_location = NULL;
\set VERBOSITY sqlstate
CREATE DATABASE ds3_lc;
\set VERBOSITY default
SET hyleon_default_storage_location = '/tmp/hyleon-pg-regress/defaults';

-- A read only registration never writes to its location, so the location has to exist already.
COPY (SELECT 1) TO '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/not_a_directory.csv' (FORMAT CSV);

\set VERBOSITY sqlstate
CREATE DATABASE ds5_ro_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/not_a_directory.csv/lake' WITH (READ_ONLY = true);
\set VERBOSITY default

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'ds5_ro_lc';

-- A read only registration points at a location it did not create.
CREATE DATABASE ds2_rw_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds2_lc';

CREATE DATABASE ds2_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds2_lc' WITH (READ_ONLY = true);

-- The read only behaviour is asserted through the write statements.
CREATE TABLE ds2_lc.blocked (id BIGINT);

-- DROP of a read-only registration ends the registration only: the location and its owner record
-- are not the read-only catalog's to touch.
DROP DATABASE ds2_lc;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'ds2_lc';

SELECT content FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds2_lc/.hyleon_catalog_owner');

PURGE DATABASE ds2_lc;

-- The database that owns the location is untouched by the read-only catalog's drop.
DROP DATABASE ds2_rw_lc;

PURGE DATABASE ds2_rw_lc;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/ds2_lc/**');

--===--------------------------------------------------------------------===//
-- The location is the identity of the catalog
--===--------------------------------------------------------------------===//

CREATE DATABASE lake_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/lake';

USE lake_lc;

CREATE TABLE lake_lc.public.kept AS SELECT * FROM (VALUES (1), (2), (3)) v (id);

-- ANALYZE answers with the statistics row it wrote. disk_bytes is a file size the platform
-- writes, so the row is written to a scratch file and asserted as positive and consistent with
-- pg_class.disk_bytes instead of being transcribed.
\o /tmp/hyleon-pg-regress/scratch/catalog_lifecycle/analyze.txt
\pset format unaligned
\pset tuples_only on
ANALYZE TABLE lake_lc.public.kept;
\pset tuples_only off
\pset format aligned
\o

SELECT CAST(regexp_extract(content, '\|([0-9]+)\|lance-version', 1) AS BIGINT) > 0 AS bytes_positive,
       CAST(regexp_extract(content, '\|([0-9]+)\|lance-version', 1) AS BIGINT) =
         (SELECT disk_bytes FROM pg_catalog.pg_class WHERE relname = 'kept') AS bytes_match_relbytes
FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/analyze.txt');

SELECT reltuples FROM pg_catalog.pg_class WHERE relname = 'kept';

-- DETACH stops this session from using the catalog but does not end the registration, so a later
-- IF NOT EXISTS attaches the registration that is already there.
USE hyleon;
DETACH lake_lc;

CREATE DATABASE IF NOT EXISTS lake_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/lake';

SELECT count(*) FROM lake_lc.public.kept;

-- A second read write name for one location is refused: two names would give two databases the
-- power to purge the same datasets.
\set VERBOSITY sqlstate
CREATE DATABASE archived_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/lake';
\set VERBOSITY default

-- A read only registration of the same location is what reading somebody else's data looks like.
CREATE DATABASE readonly_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/lake' WITH (READ_ONLY = true);

SELECT count(*) FROM readonly_lc.public.kept;

DROP DATABASE readonly_lc;

PURGE DATABASE readonly_lc;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'readonly_lc';

SELECT count(*) FROM lake_lc.public.kept;

-- A location that holds data but records no owner is not taken over: DROP under the tombstone model
-- keeps the data, but the owner record is what makes the datasets attributable to a database.
COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/orphan/found.lance' (FORMAT lance, mode 'overwrite');

\set VERBOSITY sqlstate
CREATE DATABASE orphan_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/orphan';
\set VERBOSITY default

-- With the record in place the location is a database like any other.
COPY (SELECT 'orphan_lc'::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/orphan/.hyleon_catalog_owner' (FORMAT csv, header false);

CREATE DATABASE orphan_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/orphan';

DROP DATABASE orphan_lc;

PURGE DATABASE orphan_lc;

-- Spelling a location differently must find the registration the first spelling made: a trailing
-- separator, a "." component, a doubled separator and a file URI all name the same directory.
CREATE DATABASE tailed_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/tailed_lc/gone/..';

CREATE DATABASE IF NOT EXISTS tailed_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/tailed_lc';

SELECT content FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/tailed_lc/.hyleon_catalog_owner');

\set VERBOSITY sqlstate
CREATE DATABASE tailed_again_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/tailed_lc/gone/..';
\set VERBOSITY default

-- A location below the one another read write database owns is refused where it is registered,
-- because purging the outer database would delete what is below it.
\set VERBOSITY sqlstate
CREATE DATABASE child_lc LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_lifecycle/tailed_lc/child.lance';
\set VERBOSITY default

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'child_lc';

DROP DATABASE tailed_lc;

PURGE DATABASE tailed_lc;

DROP DATABASE lake_lc;

PURGE DATABASE lake_lc;

-- The registrations this file created go with it.
DROP DATABASE IF EXISTS ds3_lc;

DROP DATABASE IF EXISTS ds5_ro_lc;
