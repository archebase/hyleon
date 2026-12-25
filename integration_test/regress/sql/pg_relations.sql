-- pg_catalog.pg_relations is the lifecycle listing: one row per database, schema and table with
-- its state and the location its data lives at. A dropped object stays listed with state = dropped;
-- a purged one has no row at all. Directory namespaces attached without a registry have no rows.

CREATE DATABASE rel_db LOCATION '/tmp/hyleon-pg-regress/scratch/pg_relations/rel_db';

CREATE SCHEMA rel_db.s1;

CREATE TABLE rel_db.public.t (id BIGINT);

INSERT INTO rel_db.public.t VALUES (1);

CREATE TABLE rel_db.s1.u AS SELECT 1 AS id;

-- Live rows: one per lifecycle object, with the database, schema and object names of its level.
SELECT object_type, catalog_name, schema_name, object_name, state
FROM pg_catalog.pg_relations WHERE catalog_name = 'rel_db'
ORDER BY object_type, schema_name, object_name;

-- A table row carries its dataset version and its location; a database or schema row has no dataset
-- version.
SELECT count(*) FROM pg_catalog.pg_relations
WHERE catalog_name = 'rel_db' AND object_type = 'table'
  AND dataset_version LIKE 'lance-version:%' AND location LIKE '%/rel_db%';

SELECT count(*) FROM pg_catalog.pg_relations
WHERE catalog_name = 'rel_db' AND object_type <> 'table' AND dataset_version IS NULL;

-- The object id is the identity the row keeps across DROP and RESTORE.
SELECT object_id AS rel_t_id FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'rel_db' AND object_name = 't' \gset

-- A dropped table is still listed; a dropped schema tombstones its subtree; a dropped database
-- tombstones every level below it.
DROP TABLE rel_db.public.t;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'rel_db' ORDER BY object_type, schema_name, object_name;

DROP SCHEMA rel_db.s1;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'rel_db' ORDER BY object_type, schema_name, object_name;

DROP DATABASE rel_db;

SELECT object_type, schema_name, object_name, state FROM pg_catalog.pg_relations
WHERE catalog_name = 'rel_db' ORDER BY object_type, schema_name, object_name;

-- RESTORE brings the subtree back with the same ids.
RESTORE DATABASE rel_db;

SELECT count(*) FROM rel_db.s1.u;

SELECT (SELECT object_id FROM pg_catalog.pg_relations
        WHERE object_type = 'table' AND catalog_name = 'rel_db' AND object_name = 't') = :rel_t_id AS same_id;

-- PURGE ends the rows: a purged object is not visible on any surface.
DROP DATABASE rel_db;

PURGE DATABASE rel_db;

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'rel_db';

-- A purged table has no row either, while a live one does.
CREATE DATABASE rel_purge LOCATION '/tmp/hyleon-pg-regress/scratch/pg_relations/rel_purge';

CREATE TABLE rel_purge.public.gone (id BIGINT);

DROP TABLE rel_purge.public.gone;

PURGE TABLE rel_purge.public.gone;

SELECT count(*) FROM pg_catalog.pg_relations
WHERE catalog_name = 'rel_purge' AND object_type = 'table';

DROP DATABASE rel_purge;

PURGE DATABASE rel_purge;

-- Directory namespace tables are not lifecycle objects and have no pg_relations row.
COPY (SELECT 1::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/pg_relations/plain/report.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/pg_relations/plain' AS rel_plain (TYPE LANCE);

SELECT count(*) FROM pg_catalog.pg_relations WHERE catalog_name = 'rel_plain';

DETACH rel_plain;
