-- Database lifecycle and the pg_database surface. CREATE DATABASE names the location its data
-- lives at and the options it is registered with; DROP is a logical tombstone that keeps the
-- catalog row and the datasets; RESTORE takes the tombstone back; PURGE is the only statement that
-- deletes data. Every registration this file creates is purged at the end, so a file that runs later
-- on the shared store inherits nothing.
--
-- A location is asserted with LIKE on its last components: /tmp is a symlink to /private/tmp on
-- macOS and a directory of its own on the CI image, and location is the recorded location.

CREATE DATABASE dbm_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake';

-- pg_database records where its data lives, how it is stored, who owns it, how a remote one is
-- reached and whether it is live or dropped.
SELECT datname, storage, ownership, state, endpoint,
       location LIKE '%/catalog_databases/dbm_lake' AS location_is_the_storage
FROM pg_catalog.pg_database WHERE datname = 'dbm_lake';

-- The new catalog is attached and usable right away.
CREATE TABLE dbm_lake.public.events (id BIGINT, label VARCHAR);

INSERT INTO dbm_lake.public.events VALUES (1, 'first');

SELECT count(*) FROM dbm_lake.public.events;

-- Registering the same name twice needs IF NOT EXISTS, and the existing registration is kept.
CREATE DATABASE dbm_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake';

CREATE DATABASE IF NOT EXISTS dbm_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake';

-- Asking for a different location under an existing name is a mistake, not a request to move.
\set VERBOSITY sqlstate
CREATE DATABASE IF NOT EXISTS dbm_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/elsewhere';
\set VERBOSITY default

-- A read only registration reads a location another database owns and owns nothing itself.
CREATE DATABASE dbm_ro LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake' WITH (READ_ONLY = true);

SELECT datname, ownership, state FROM pg_catalog.pg_database
WHERE datname IN ('dbm_lake', 'dbm_ro') ORDER BY datname;

SELECT count(*) FROM dbm_ro.public.events;

-- A remote database records the endpoint its service answers at and the storage that says the
-- datasets belong to that service.
CREATE DATABASE dbm_remote LOCATION 'dbm_remote_ns' WITH (ENDPOINT = 'http://127.0.0.1:9');

SELECT datname, storage, endpoint, state FROM pg_catalog.pg_database
WHERE datname = 'dbm_remote';

-- All three are lifecycle objects: pg_relations lists the database rows, live ones included.
SELECT object_type, catalog_name, object_name, state
FROM pg_catalog.pg_relations
WHERE catalog_name IN ('dbm_lake', 'dbm_ro', 'dbm_remote')
ORDER BY catalog_name, object_type, object_name;

-- DROP DATABASE ends visibility and keeps the catalog row and every dataset.
SELECT object_id AS dbm_id FROM pg_catalog.pg_relations
WHERE object_type = 'database' AND catalog_name = 'dbm_lake' \gset

DROP DATABASE dbm_lake;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'dbm_lake';

SELECT object_name AS datname, state FROM pg_catalog.pg_relations
WHERE object_type = 'database' AND object_name = 'dbm_lake';

SELECT object_type, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'dbm_lake' ORDER BY object_type, object_name;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake/events.lance/**');

-- A tombstone keeps the name: CREATE against it is refused, so the retained data cannot be
-- silently orphaned; RESTORE or PURGE is the way forward.
\set VERBOSITY sqlstate
CREATE DATABASE dbm_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake';
\set VERBOSITY default

-- RESTORE takes the same row back: the id, the location, the subtree and the data are the ones
-- the drop kept.
RESTORE DATABASE dbm_lake;

SELECT count(*) FROM dbm_lake.public.events;

SELECT (SELECT object_id FROM pg_catalog.pg_relations
        WHERE object_type = 'database' AND catalog_name = 'dbm_lake') = :dbm_id AS same_id;

SELECT datname, state FROM pg_catalog.pg_database WHERE datname = 'dbm_lake';

-- RESTORE ... AS restores the same object under a new name. The old name is free again, and the
-- owner record of the location names the database that now owns it.
DROP DATABASE dbm_lake;

RESTORE DATABASE dbm_lake AS dbm_lake_restored;

SELECT count(*) FROM dbm_lake_restored.public.events;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'dbm_lake';

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'dbm_lake';

SELECT content FROM read_text('/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake/.hyleon_catalog_owner');

-- DROP DATABASE tombstones the whole subtree; RESTORE brings the subtree back.
CREATE SCHEMA dbm_lake_restored.s1;

CREATE TABLE dbm_lake_restored.s1.kept (id BIGINT);

INSERT INTO dbm_lake_restored.s1.kept VALUES (1);

DROP DATABASE dbm_lake_restored;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'dbm_lake_restored' ORDER BY object_type, object_name;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake/s1/kept.lance/**');

RESTORE DATABASE dbm_lake_restored;

SELECT count(*) FROM dbm_lake_restored.s1.kept;

-- PURGE is the only statement that deletes the datasets, and it leaves no row behind.
DROP DATABASE dbm_lake_restored;

PURGE DATABASE dbm_lake_restored;

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'dbm_lake_restored';

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'dbm_lake_restored';

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake/**');

-- A live object is not a purge's to clean.
\set VERBOSITY sqlstate
PURGE DATABASE dbm_ro;
\set VERBOSITY default

-- DROP on a read only registration ends the registration and leaves the location alone; PURGE ends
-- the row and never deletes data the registration does not own.
DROP DATABASE dbm_ro;

PURGE DATABASE dbm_ro;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_lake/events.lance/**');

-- A default database cannot be dropped: the session has to move off it first.
CREATE DATABASE dbm_default LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_databases/dbm_default';

USE dbm_default;

DROP DATABASE dbm_default;

USE hyleon;

DROP DATABASE dbm_default;

PURGE DATABASE dbm_default;

-- DROP of a name that is not there needs IF EXISTS.
DROP DATABASE dbm_missing;

DROP DATABASE IF EXISTS dbm_missing;


-- CREATE DATABASE with no LOCATION derives the location from server.default_storage_location.
CREATE DATABASE dbm_derived;

SELECT datname, state, location LIKE '%/defaults/dbm_derived' AS derived_location
FROM pg_catalog.pg_database WHERE datname = 'dbm_derived';

CREATE TABLE dbm_derived.public.events (id BIGINT);

INSERT INTO dbm_derived.public.events VALUES (1);

SELECT count(*) FROM dbm_derived.public.events;

DROP DATABASE dbm_derived;

RESTORE DATABASE dbm_derived;

SELECT count(*) FROM dbm_derived.public.events;

DROP DATABASE dbm_derived;

PURGE DATABASE dbm_derived;

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'dbm_derived';

-- The registrations this file made go with it.
DROP DATABASE dbm_remote;

PURGE DATABASE dbm_remote;
