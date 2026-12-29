-- The pg_catalog extension columns are the display contract: the state, location, dataset version
-- and statistics of an object are read from pg_class, its schema from pg_namespace and its catalog
-- from pg_database. ANALYZE does not collect column statistics. The hyleon_* functions are not part
-- of the contract.
--
-- FLOAT[N] columns are displayed as float4[] through the PostgreSQL compatibility layer.

CREATE SCHEMA display_s;

CREATE TABLE display_s.display_t (id INTEGER, note VARCHAR, embedding FLOAT[4]);

INSERT INTO display_s.display_t VALUES (1, 'a', [1.0, 2.0, 3.0, 4.0]::FLOAT[4]), (2, NULL, [5.0, 6.0, 7.0, 8.0]::FLOAT[4]);

ANALYZE TABLE display_s.display_t \g /dev/null

-- pg_class carries the lifecycle state, the recorded location, the dataset version and the
-- statistics of the current version.
SELECT relname, state, location LIKE '%/display_s/t.lance' AS location_is_the_storage,
       dataset_version LIKE 'lance-version:%' AS has_dataset_version,
       reltuples, fragments > 0 AS has_fragments, disk_bytes > 0 AS has_bytes,
       purge_started_at IS NULL AS purge_not_started
FROM pg_catalog.pg_class WHERE oid = 'display_s.display_t'::regclass;

-- pg_namespace carries the schema state and its directory.
SELECT nspname, state, location LIKE '%/display_s' AS location_is_the_schema
FROM pg_catalog.pg_namespace WHERE nspname = 'display_s';

-- pg_database carries the catalog state, its location, storage, ownership and endpoint.
SELECT datname, state, storage, ownership, endpoint
FROM pg_catalog.pg_database WHERE datname = 'hyleon';

-- FLOAT[4] is displayed as float4[] by every entrance that names a type.
SELECT attname, format_type(atttypid, atttypmod) AS type
FROM pg_catalog.pg_attribute
WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class WHERE relname = 'display_t') AND attnum > 0
ORDER BY attnum;

-- ANALYZE does not collect or store column statistics, so pg_stats is not provided.
\set VERBOSITY sqlstate
SELECT count(*) FROM pg_catalog.pg_stats;
\set VERBOSITY default

-- A dropped object leaves the standard view and stays visible in the extension view.
DROP TABLE display_s.display_t;

SELECT state FROM pg_catalog.pg_relations WHERE object_type = 'table'
  AND catalog_name = current_database() AND schema_name = 'display_s' AND object_name = 'display_t';

DROP SCHEMA display_s;

PURGE SCHEMA display_s;
