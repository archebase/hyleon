-- Space is computed from Lance metadata when it is asked for, not stored: pg_relation_size is the
-- bytes of the current dataset version, pg_total_relation_size adds the files only old versions,
-- indexes and deletion files reference, pg_reclaimable_bytes is what VACUUM would remove next, and
-- pg_database_size sums the tables of a database.
--
-- The values are not pinned as numbers: what is pinned is the relation between them, which is the
-- contract a tool uses.

CREATE DATABASE size_db LOCATION '/tmp/hyleon-pg-regress/scratch/relation_size/size_db';

USE size_db;

CREATE TABLE size_db.public.size_t AS SELECT * FROM (VALUES (1), (2), (3)) v (id);

INSERT INTO size_db.public.size_t VALUES (4);

\o /dev/null
OPTIMIZE TABLE public.size_t;
\o

SELECT pg_relation_size('public.size_t'::regclass) > 0 AS live_bytes_positive;

SELECT pg_total_relation_size('public.size_t'::regclass)
       >= pg_relation_size('public.size_t'::regclass) AS total_covers_live;

SELECT pg_reclaimable_bytes('public.size_t'::regclass) > 0 AS reclaimable_positive;

\o /dev/null
VACUUM TABLE public.size_t;
\o

SELECT pg_reclaimable_bytes('public.size_t'::regclass) = 0 AS reclaimable_after_vacuum;

-- The integer oid form names the same relation as the regclass form.
SELECT oid AS size_t_oid FROM pg_catalog.pg_class WHERE relname = 'size_t' \gset

SELECT pg_relation_size(:size_t_oid) = pg_relation_size('public.size_t'::regclass) AS oid_and_regclass_agree;

-- A database is at least as large as one of its tables, dropped objects included.
SELECT pg_database_size('size_db') >= pg_total_relation_size('public.size_t'::regclass) AS database_covers_table;

SELECT pg_database_size('size_db') AS db_size_before \gset

DROP TABLE size_db.public.size_t;

SELECT pg_database_size('size_db') >= :db_size_before AS dropped_object_still_counted;

-- A database with no table of this registry answers 0, not an error.
SELECT pg_database_size('memory') = 0 AS memory_is_zero,
       pg_database_size('system') = 0 AS system_is_zero;

-- A name that is not a relation of this database is an error.
\set VERBOSITY sqlstate
SELECT pg_relation_size('public.missing'::regclass);
\set VERBOSITY default

USE hyleon;

DROP DATABASE size_db;

PURGE DATABASE size_db;
