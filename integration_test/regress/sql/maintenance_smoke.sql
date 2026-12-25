-- Maintenance SQL surface supports both dataset paths and registered tables: OPTIMIZE compacts,
-- VACUUM reclaims, and the TABLE keyword is optional in front of both targets. A bare statement
-- works on every live table of the current default database.
--
-- A maintenance answer carries a metrics JSON whose byte counters move by a few bytes between runs,
-- so answers are captured and asserted by operation, target and non-negative counters.

CREATE DATABASE smoke_db LOCATION '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/smoke_db';

CREATE TABLE smoke_db.public.b AS SELECT 1::BIGINT AS id;

CREATE TABLE smoke_db.public.a AS SELECT 2::BIGINT AS id;

CREATE SCHEMA smoke_db.s1;

CREATE TABLE smoke_db.s1.c AS SELECT 3::BIGINT AS id;

USE smoke_db;

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/bare_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE;
\pset tuples_only off
\pset format aligned
\o

-- One row per live table, ordered by schema name and then table name, with the dataset URI as
-- Target; the metrics JSON is folded away so the transcript stays byte-identical.
SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' || split_part(x, '|', 2)
       )) AS bare_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/bare_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/bare_vacuum.txt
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
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/bare_vacuum.txt');

-- An empty result when the default database has no live table.
CREATE DATABASE smoke_empty LOCATION '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/smoke_empty';

USE smoke_empty;

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/empty_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE;
\pset tuples_only off
\pset format aligned
\o

SELECT length(rtrim(content)) = 0 AS empty_database_has_no_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/empty_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/empty_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM;
\pset tuples_only off
\pset format aligned
\o

SELECT length(rtrim(content)) = 0 AS empty_database_has_no_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/empty_vacuum.txt');

-- OPTIMIZE TABLE and VACUUM TABLE need a target; CREATE INDEX needs an index name.
\set VERBOSITY sqlstate
OPTIMIZE TABLE;
CREATE INDEX;
VACUUM TABLE;
\set VERBOSITY default

COPY (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance')
TO '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance' (FORMAT lance, mode 'overwrite');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance';

-- The TABLE keyword is optional and the keywords are case insensitive.
\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/path_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance';
OPTIMIZE TABLE '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance';
optimize table '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance';
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' || split_part(x, '|', 2)
       )) AS path_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/path_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/path_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance' WITH (
  older_than_seconds = 0,
  delete_unverified = false,
  error_if_tagged_old_versions = true
);
VACUUM TABLE '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp/maintenance_smoke.lance' WITH (
  older_than_seconds = 0,
  delete_unverified = false,
  error_if_tagged_old_versions = true
);
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' ||
              (split_part(x, '|', 2) LIKE '%/maintenance_smoke.lance')::VARCHAR || '|' ||
              (CAST(json_extract(split_part(x, '|', 3), '$.bytes_removed') AS BIGINT) >= 0)::VARCHAR
       )) AS path_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/path_vacuum.txt');

ATTACH '/tmp/hyleon-pg-regress/scratch/maintenance_smoke/tmp' AS maintenance_ns_maintenance_smoke (TYPE LANCE);

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/ns_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE maintenance_ns_maintenance_smoke.public.maintenance_smoke;
OPTIMIZE TABLE maintenance_ns_maintenance_smoke.public.maintenance_smoke;
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' || split_part(x, '|', 2)
       )) AS ns_optimize_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/ns_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/maintenance_smoke/ns_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM maintenance_ns_maintenance_smoke.public.maintenance_smoke WITH (
  older_than_seconds = 0,
  delete_unverified = false,
  error_if_tagged_old_versions = true
);
VACUUM TABLE maintenance_ns_maintenance_smoke.public.maintenance_smoke WITH (
  older_than_seconds = 0,
  delete_unverified = false
);
\pset tuples_only off
\pset format aligned
\o

SELECT unnest(list_transform(
         string_split(rtrim(content), chr(10)),
         x -> split_part(x, '|', 1) || '|' ||
              (split_part(x, '|', 2) LIKE '%/maintenance_smoke.lance')::VARCHAR || '|' ||
              (CAST(json_extract(split_part(x, '|', 3), '$.old_versions') AS BIGINT) >= 0)::VARCHAR
       )) AS ns_vacuum_row
FROM read_text('/tmp/hyleon-pg-regress/scratch/maintenance_smoke/ns_vacuum.txt');

DETACH maintenance_ns_maintenance_smoke;

-- VACUUM FULL names the statement that replaced it.
VACUUM FULL smoke_db.public.a;

USE hyleon;

DROP DATABASE smoke_db;

PURGE DATABASE smoke_db;

DROP DATABASE smoke_empty;

PURGE DATABASE smoke_empty;
