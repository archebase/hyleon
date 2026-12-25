-- A table moved to another catalog, and a catalog attached again, keep their rows. DROP DATABASE
-- is a tombstone now: the datasets below the location stay until PURGE DATABASE ends them, which is
-- what keeps a table whose dataset lives under another catalog restorable.
--
-- Locations are asserted with LIKE on their tail, because /tmp spells differently on macOS and on
-- the CI image.

CREATE DATABASE mv_west LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_move/west';

CREATE DATABASE mv_east LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_move/east';

CREATE TABLE mv_west.public.t AS SELECT * FROM (VALUES (1), (2)) v (id);

-- A table moves to a schema of another catalog: the row's catalog and schema change, the dataset
-- stays where it is, and the location is restated as an absolute path against the catalog that now
-- holds the row.
CREATE SCHEMA mv_east.s2;

ALTER TABLE mv_west.public.t SET SCHEMA mv_east.s2;

SELECT count(*) FROM mv_east.s2.t;

SELECT location LIKE '%/west/t.lance' AS under_west FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'mv_east' AND object_name = 't';

\set VERBOSITY sqlstate
SELECT count(*) FROM mv_west.public.t;
\set VERBOSITY default

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_table_move/west/t.lance/**');

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_table_move/east/t.lance/**');

-- A catalog attached again reads the rows it left behind: the schemas and tables of a registry
-- catalog are its rows, not the directories below its location.
DETACH mv_east;

CREATE DATABASE IF NOT EXISTS mv_east LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_move/east';

SELECT count(*) FROM mv_east.s2.t;

-- A dataset nobody registered is not a table in this session. It is picked up when the catalog is
-- attached again, which is how a lake written before the registry recorded tables comes in.
COPY (SELECT 9::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/catalog_table_move/east/ghost.lance' (FORMAT lance, mode 'overwrite');

\set VERBOSITY sqlstate
SELECT count(*) FROM mv_east.public.ghost;
\set VERBOSITY default

DETACH mv_east;

CREATE DATABASE IF NOT EXISTS mv_east LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_move/east';

SELECT count(*) FROM mv_east.public.ghost;

-- DROP DATABASE keeps the datasets below the location, so the table the other catalog holds still
-- reads its data after the location's catalog is tombstoned.
DROP DATABASE mv_west;

SELECT count(*) FROM mv_east.s2.t;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/catalog_table_move/west/t.lance/**');

-- PURGE refuses while another row, live or dropped and in any catalog, still names a dataset below
-- the location; the tombstone in the other catalog is part of what protects the data.
CREATE DATABASE mv_departed LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_move/departed';

CREATE TABLE mv_departed.public.lost AS SELECT 1 AS id;

ALTER TABLE mv_departed.public.lost SET SCHEMA mv_east.s2;

DROP TABLE mv_east.s2.lost;

DROP DATABASE mv_departed;

\set VERBOSITY sqlstate
PURGE DATABASE mv_departed;
\set VERBOSITY default

SELECT object_type, object_name, state FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'mv_east' AND object_name = 'lost';

-- Once the tombstone that named the dataset is purged, the location has no reader left and the
-- database can be purged.
PURGE TABLE mv_east.s2.lost;

PURGE DATABASE mv_departed;

\set VERBOSITY sqlstate
RESTORE TABLE mv_east.s2.lost;
\set VERBOSITY default

-- A tombstone is restorable while its dataset is still there; a purged name has no row at all.
SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'mv_east' AND object_name = 'lost';

-- The table whose dataset was kept by the tombstoned location is still restorable after the drop.
DROP TABLE mv_east.s2.t;

RESTORE TABLE mv_east.s2.t;

SELECT count(*) FROM mv_east.s2.t;

-- The registrations this file made go with it.
DROP DATABASE mv_east;

PURGE DATABASE mv_east;

PURGE DATABASE mv_west;
