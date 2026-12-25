-- What DROP is allowed to do. A drop is a logical tombstone: it detaches the catalog, keeps the
-- row and the data, and never deletes anything. The rules that protect data belong to PURGE; the
-- rules here are the ones a statement can decide before it changes the registry: which database a
-- session may end, which location may be claimed, and which registration may exist at all.
--
-- Locations are compared through the recorded value and LIKE on their tail, because /tmp spells
-- differently on macOS and on the CI image.

-- A database that is the session default cannot be dropped: the session has to move off it first,
-- and the refused statement leaves the registration and the dataset alone.
CREATE DATABASE def_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/def_own';

CREATE TABLE def_own.public.t (a BIGINT);

INSERT INTO def_own.public.t VALUES (1);

USE def_own;

DROP DATABASE def_own;

SELECT count(*) FROM def_own.public.t;

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'def_own';

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/def_own/t.lance/**');

USE hyleon;

DROP DATABASE def_own;

PURGE DATABASE def_own;

-- A read write database owns its storage location: a second name cannot register the same location,
-- because purging either one would delete the datasets of the other.
CREATE DATABASE owner_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/owned';

CREATE TABLE owner_own.public.t (a BIGINT);

INSERT INTO owner_own.public.t VALUES (1);

\set VERBOSITY sqlstate
CREATE DATABASE intruder_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/owned';
\set VERBOSITY default

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'intruder_own';

-- A read only registration owns nothing, so pointing it at a location another database owns stays
-- allowed: this is what reading somebody else's data looks like.
CREATE DATABASE viewer_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/owned' WITH (READ_ONLY = true);

SELECT count(*) FROM viewer_own.public.t;

-- A location inside another database's location would be deleted with the outer one, so the
-- registration is refused where it is made, whichever way the inner location is spelled.
CREATE DATABASE outer_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/nested';

CREATE TABLE outer_own.public.p (a BIGINT);

INSERT INTO outer_own.public.p VALUES (1);

\set VERBOSITY sqlstate
CREATE DATABASE inner_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/nested/sub';
CREATE DATABASE inner_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/nested/./sub';
CREATE DATABASE inner_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/nested/missing/../sub';
\set VERBOSITY default

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'inner_own';

SELECT count(*) FROM outer_own.public.p;

-- A location that holds data but records no owner is not taken over: what is below it may belong
-- to a database whose registry this session does not read.
COPY (SELECT 1::BIGINT AS x) TO '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan/found.lance' (FORMAT lance, mode 'overwrite');

\set VERBOSITY sqlstate
CREATE DATABASE orphan_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan';
\set VERBOSITY default

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'orphan_own';

-- With the record in place the location is a database like any other.
COPY (SELECT 'orphan_own'::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan/.hyleon_catalog_owner' (FORMAT csv, header false);

CREATE DATABASE orphan_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan';

CREATE TABLE orphan_own.public.t (x BIGINT);

INSERT INTO orphan_own.public.t VALUES (1);

-- A lost or emptied record does not block a DROP, because a drop deletes nothing: the statement
-- ends the registration and leaves what is below the location where it is.
COPY (SELECT NULL::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan/.hyleon_catalog_owner' (FORMAT csv, header false);

DROP DATABASE orphan_own;

SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'database' AND object_name = 'orphan_own' AND state = 'dropped';

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan/**');

-- The tombstone still records the location; restoring the owner record is what makes the data
-- attributable again, and then RESTORE takes the registration back.
COPY (SELECT 'orphan_own'::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan/.hyleon_catalog_owner' (FORMAT csv, header false);

RESTORE DATABASE orphan_own;

SELECT count(*) FROM orphan_own.public.t;

DROP DATABASE orphan_own;

PURGE DATABASE orphan_own;

-- A record that names the database owning the location can be repaired by hand; without it the
-- purge refuses. The repair is the statement a deployment runs for a lost registry file.
COPY (SELECT 1::BIGINT AS x) TO '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan2/found.lance' (FORMAT lance, mode 'overwrite');

COPY (SELECT 'orphan_own2'::VARCHAR AS owner) TO '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan2/.hyleon_catalog_owner' (FORMAT csv, header false);

CREATE DATABASE orphan_own2 LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan2';

CREATE TABLE orphan_own2.public.t (x BIGINT);

INSERT INTO orphan_own2.public.t VALUES (1);

DROP DATABASE orphan_own2;

PURGE DATABASE orphan_own2;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/orphan2/**');

-- A read only registration at the location of a read write database ends when DROP ends it, and
-- the data is still the owner's because the owner kept it.
CREATE DATABASE owned_ro_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/owned_ro';

CREATE TABLE owned_ro_own.public.t (x BIGINT);

INSERT INTO owned_ro_own.public.t VALUES (1);

CREATE DATABASE readonly_own LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/owned_ro' WITH (READ_ONLY = true);

SELECT count(*) FROM readonly_own.public.t;

-- DETACH stops this session from using the registration; DROP still works and only ends it.
DETACH DATABASE readonly_own;

DROP DATABASE readonly_own;

PURGE DATABASE readonly_own;

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'readonly_own';

-- The read only registration left the data alone, and the owner keeps reading it.
SELECT count(*) FROM owned_ro_own.public.t;

DROP DATABASE owned_ro_own;

PURGE DATABASE owned_ro_own;

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_drop_safety/owned_ro/**');

-- A remote catalog declares its storage and serves its service's tables; DROP ends the registration
-- and PURGE has no data of this registry to delete.
CREATE DATABASE remote_own LOCATION 'remote_ns' WITH (ENDPOINT = 'http://127.0.0.1:9');

DROP DATABASE remote_own;

PURGE DATABASE remote_own;

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'remote_own';

-- The registrations this file created go with it.
DROP DATABASE outer_own;

PURGE DATABASE outer_own;

DROP DATABASE viewer_own;

PURGE DATABASE viewer_own;

DROP DATABASE owner_own;

PURGE DATABASE owner_own;
