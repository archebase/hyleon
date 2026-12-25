-- ALTER TABLE ... SWAP WITH exchanges two names and moves no data. The rows keep their id and
-- their location, so a swap is a name-level rollback and never a copy.

CREATE DATABASE swp_lake LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_table_swap/sw';

CREATE TABLE swp_lake.public.a AS SELECT 1 AS id;

CREATE TABLE swp_lake.public.b AS SELECT 2 AS id;

-- The two rows hold the locations their datasets were created at.
SELECT object_name, location FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'swp_lake' ORDER BY object_name;

-- The two names exchange what they point at: the rows keep their id and their location, so the
-- dataset of "a" is what "b" now reads and nothing was copied.
ALTER TABLE swp_lake.public.a SWAP WITH swp_lake.public.b;

SELECT sum(id) FROM swp_lake.public.a;

SELECT sum(id) FROM swp_lake.public.b;

SELECT object_name, location FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'swp_lake' ORDER BY object_name;

-- A swap works across schemas of the same catalog, and the location still does not follow the name.
CREATE SCHEMA swp_lake.s2;

CREATE TABLE swp_lake.s2.c AS SELECT 3 AS id;

ALTER TABLE swp_lake.public.a SWAP WITH swp_lake.s2.c;

SELECT sum(id) FROM swp_lake.s2.a;

SELECT sum(id) FROM swp_lake.public.c;

-- Both names have to be tables of one catalog.
ALTER TABLE swp_lake.public.b SWAP WITH swp_lake.public.missing;

-- The registration this file made goes with it.
DROP DATABASE swp_lake;

PURGE DATABASE swp_lake;
