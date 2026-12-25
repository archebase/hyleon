-- The standard SQL surface for Lance maintenance: OPTIMIZE and VACUUM take a dataset path or a
-- table name, the TABLE keyword is optional, and a bare statement works on every live table of the
-- current default database. Index maintenance is not a path statement: an index lives on a
-- registry-backed table.
--
-- A maintenance answer carries a metrics JSON whose byte counters move by a few bytes between runs,
-- so answers are captured and asserted by operation, target and non-negative counters.

CREATE DATABASE surface_db LOCATION '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/surface_db';

CREATE TABLE surface_db.public.a AS SELECT 1::BIGINT AS id;

CREATE TABLE surface_db.public.b AS SELECT 2::BIGINT AS id;

CREATE SCHEMA surface_db.s1;

CREATE TABLE surface_db.s1.c AS SELECT 3::BIGINT AS id;

USE surface_db;

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/bare_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE;
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' || split_part(x, '|', 2)
       )) AS bare_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/bare_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/bare_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM;
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' || split_part(x, '|', 2)
       )) AS bare_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/bare_vacuum.txt');

-- An empty result when the default database has no live table.
CREATE DATABASE surface_empty LOCATION '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/surface_empty';

USE surface_empty;

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/empty_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE;
\pset tuples_only off
\pset format aligned
\o

SELECT length(rtrim(content)) = 0 AS empty_database_has_no_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/empty_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/empty_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM;
\pset tuples_only off
\pset format aligned
\o

SELECT length(rtrim(content)) = 0 AS empty_database_has_no_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/empty_vacuum.txt');

-- A non-registry default database answers with no rows.
USE hyleon;

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/memory_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE;
\pset tuples_only off
\pset format aligned
\o

SELECT length(rtrim(content)) = 0 AS memory_has_no_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/memory_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/memory_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM;
\pset tuples_only off
\pset format aligned
\o

SELECT length(rtrim(content)) = 0 AS memory_has_no_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/memory_vacuum.txt');

-- Statements that name no target keep their parse errors; the target is optional only without the
-- TABLE keyword, and CREATE INDEX requires an index name.
\set VERBOSITY sqlstate
OPTIMIZE TABLE;
CREATE INDEX;
VACUUM TABLE;
\set VERBOSITY default

-- A dataset path is not an index target: indexes are catalog objects of registry-backed tables.
\set VERBOSITY sqlstate
CREATE INDEX id_btree_surface ON '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/surface_db/a.lance' USING BTREE (id);
\set VERBOSITY default

-- Path and namespace targets stay dataset maintenance.
COPY (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance')
TO '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/tmp/maintenance_sql_surface.lance' (FORMAT lance, mode 'overwrite');

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/path_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/tmp/maintenance_sql_surface.lance' WITH (
  target_rows_per_fragment = 1024
);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/maintenance_sql_surface.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/path_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/path_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/tmp/maintenance_sql_surface.lance' WITH (
  older_than_seconds = 0,
  delete_unverified = false,
  error_if_tagged_old_versions = true
);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/maintenance_sql_surface.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.old_versions') AS BIGINT) AS old_versions
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/path_vacuum.txt');

ATTACH '/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/tmp' AS maintenance_surface_ns_maintenance_sql_surface (TYPE LANCE);

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/ns_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE maintenance_surface_ns_maintenance_sql_surface.public.maintenance_sql_surface;
OPTIMIZE maintenance_surface_ns_maintenance_sql_surface.public.maintenance_sql_surface;
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' || split_part(x, '|', 2)
       )) AS ns_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/ns_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/ns_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM TABLE maintenance_surface_ns_maintenance_sql_surface.public.maintenance_sql_surface WITH (
  older_than_seconds = 0
);
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' ||
              (split_part(x, '|', 2) LIKE '%/maintenance_sql_surface.lance')::VARCHAR || '|' ||
              (CAST(json_extract(split_part(x, '|', 3), '$.bytes_removed') AS BIGINT) >= 0)::VARCHAR
       )) AS ns_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_sql_surface/ns_vacuum.txt');

-- A directory namespace table is not a registry-backed object, so it cannot carry a catalog index;
-- the statement says why instead of writing an index nobody can find later.
\set VERBOSITY sqlstate
CREATE INDEX ns_btree_idx ON maintenance_surface_ns_maintenance_sql_surface.public.maintenance_sql_surface USING BTREE (id);
\set VERBOSITY default

DETACH maintenance_surface_ns_maintenance_sql_surface;

-- VACUUM FULL names the statement that replaced it.
VACUUM FULL surface_db.public.a;

USE hyleon;

DROP DATABASE surface_db;

PURGE DATABASE surface_db;

DROP DATABASE surface_empty;

PURGE DATABASE surface_empty;
