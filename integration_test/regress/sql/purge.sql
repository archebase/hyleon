-- PURGE is the physical half of the object lifecycle: only a dropped object can be purged, the
-- datasets named by the subtree are deleted then, and the catalog rows, statistics and index rows go
-- with them. A purge never touches a live object or a dataset a live object still reads.
--
-- The registrations this file creates are purged at the end, so a later file on the shared store
-- starts from the state this one found.

CREATE DATABASE purge_db LOCATION '/tmp/hyleon-pg-regress/scratch/purge/purge_db';

CREATE TABLE purge_db.public.events (id BIGINT, label VARCHAR);

INSERT INTO purge_db.public.events VALUES (1, 'first');

CREATE TABLE purge_db.public.kept (id BIGINT);

INSERT INTO purge_db.public.kept VALUES (1);

-- A live table is not a purge's to remove, and a name the schema never held left nothing to purge.
\set VERBOSITY sqlstate
PURGE TABLE purge_db.public.kept;
PURGE TABLE purge_db.public.never;
\set VERBOSITY default

-- The dataset is deleted while the statement runs, so a ROLLBACK cannot bring it back.
DROP TABLE purge_db.public.events;

BEGIN;

PURGE TABLE purge_db.public.events;

ROLLBACK;

-- The tombstone is still there and the purge is what ends it.
SELECT object_type, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'purge_db' ORDER BY object_type, object_name;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/purge_db/events.lance/**');

PURGE TABLE purge_db.public.events;

SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'purge_db' AND object_name = 'events';

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/purge_db/events.lance/**');

-- A purged name has no row and no dataset: a second purge finds nothing to end.
\set VERBOSITY sqlstate
PURGE TABLE purge_db.public.events;
\set VERBOSITY default

-- A dataset a live table reads is that table's data: two rows can name one dataset, and a purge
-- refuses to take what the other row still reads.
COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/purge/purge_db/shared/t.lance' (FORMAT lance, mode 'overwrite');

CREATE TABLE purge_db.public.reader LOCATION '/tmp/hyleon-pg-regress/scratch/purge/purge_db/shared/t.lance';

CREATE TABLE purge_db.public.dropped_reader LOCATION '/tmp/hyleon-pg-regress/scratch/purge/purge_db/shared/t.lance';

DROP TABLE purge_db.public.dropped_reader;

\set VERBOSITY sqlstate
PURGE TABLE purge_db.public.dropped_reader;
\set VERBOSITY default

SELECT count(*) FROM purge_db.public.reader;

-- A schema is a subtree: DROP tombstones the schema and its tables, PURGE SCHEMA deletes their
-- datasets and the subtree rows.
CREATE SCHEMA purge_db.gone;

CREATE TABLE purge_db.gone.t (id BIGINT);

INSERT INTO purge_db.gone.t VALUES (1);

DROP SCHEMA purge_db.gone;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'purge_db' ORDER BY object_type, schema_name, object_name;

PURGE SCHEMA purge_db.gone;

\set VERBOSITY sqlstate
PURGE SCHEMA purge_db.gone;
\set VERBOSITY default

SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'schema' AND catalog_name = 'purge_db' AND object_name = 'gone';

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/purge_db/gone/**');

-- A live schema is not a purge's to remove.
CREATE SCHEMA purge_db.alive;

\set VERBOSITY sqlstate
PURGE SCHEMA purge_db.alive;
\set VERBOSITY default

DROP SCHEMA purge_db.alive;

PURGE SCHEMA purge_db.alive;

-- A database is the largest subtree: DROP tombstones the catalog and every row below it, and
-- PURGE DATABASE deletes the datasets and the rows. Rows inside the purged subtree are ignored by
-- the reader check, so the shared dataset below is collectable together with them.
DROP TABLE purge_db.public.reader;

DROP DATABASE purge_db;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'purge_db' ORDER BY object_type, schema_name, object_name;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/purge_db/shared/t.lance/**');

PURGE DATABASE purge_db;

\set VERBOSITY sqlstate
PURGE DATABASE purge_db;
\set VERBOSITY default

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'purge_db';

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'purge_db';

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/purge_db/**');

-- A live database is not a purge's to remove.
CREATE DATABASE purge_live LOCATION '/tmp/hyleon-pg-regress/scratch/purge/purge_live';

\set VERBOSITY sqlstate
PURGE DATABASE purge_live;
\set VERBOSITY default

DROP DATABASE purge_live;

PURGE DATABASE purge_live;

-- A location whose owner record is lost cannot attribute the datasets below it, so the statement
-- that deletes data is refused while the data is still there.
CREATE DATABASE purge_orphan LOCATION '/tmp/hyleon-pg-regress/scratch/purge/orphan';

CREATE TABLE purge_orphan.public.t (id BIGINT);

INSERT INTO purge_orphan.public.t VALUES (1);

DROP DATABASE purge_orphan;

COPY (SELECT NULL::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/purge/orphan/.hyleon_catalog_owner' (FORMAT csv, header false);

\set VERBOSITY sqlstate
PURGE DATABASE purge_orphan;
\set VERBOSITY default

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/orphan/**');

-- The record can be restored by hand, and the purge then proceeds.
COPY (SELECT 'purge_orphan'::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/purge/orphan/.hyleon_catalog_owner' (FORMAT csv, header false);

PURGE DATABASE purge_orphan;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/orphan/**');

-- A subdirectory that records another database as its owner is not entered: its data was never
-- part of what the purged database owned.
CREATE DATABASE purge_outer LOCATION '/tmp/hyleon-pg-regress/scratch/purge/outer';

CREATE TABLE purge_outer.public.t (id BIGINT);

INSERT INTO purge_outer.public.t VALUES (1);

COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/purge/outer/other_owner/keep.lance' (FORMAT lance, mode 'overwrite');

COPY (SELECT 'some_other_db'::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/purge/outer/other_owner/.hyleon_catalog_owner' (FORMAT csv, header false);

DROP DATABASE purge_outer;

PURGE DATABASE purge_outer;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/outer/t.lance/**');

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/outer/other_owner/keep.lance/**');

-- A read only registration is a registration of somebody else's data: PURGE ends the row and never
-- touches the location.
CREATE DATABASE purge_owner LOCATION '/tmp/hyleon-pg-regress/scratch/purge/owned';

CREATE TABLE purge_owner.public.t (id BIGINT);

INSERT INTO purge_owner.public.t VALUES (1);

CREATE DATABASE purge_viewer LOCATION '/tmp/hyleon-pg-regress/scratch/purge/owned' WITH (READ_ONLY = true);

SELECT count(*) FROM purge_viewer.public.t;

DROP DATABASE purge_viewer;

PURGE DATABASE purge_viewer;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/owned/t.lance/**');

DROP DATABASE purge_owner;

PURGE DATABASE purge_owner;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/purge/owned/**');
