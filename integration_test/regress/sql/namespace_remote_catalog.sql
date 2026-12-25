-- A remote catalog declares its storage and serves its service's tables. Merged from
-- src/physical_ai/lance/test/sql/namespace_remote_catalog.test; the catalog carries the suffix
-- `rmt`, and the metadata store it is registered in is shared with the other files of the run.

-- The namespace id is the path the catalog is registered under and the endpoint is where its
-- service answers; the datasets belong to the service, so the statement names no location.
CREATE DATABASE rmt_far LOCATION 'rmt_probe' WITH (ENDPOINT = 'http://127.0.0.1:9');

-- The service does not answer here, so the catalog is served read only and says why: one that knows
-- nothing about its service does not guess what it can do.
\set VERBOSITY sqlstate
CREATE TABLE rmt_far.public.t (id BIGINT);
\set VERBOSITY default

\set VERBOSITY sqlstate
ALTER TABLE rmt_far.public.anything RENAME TO other;
\set VERBOSITY default

-- A remote catalog keeps no table rows in this registry; the registration itself is a row.
SELECT count(*) FROM pg_catalog.pg_relations
WHERE catalog_name = 'rmt_far' AND object_type = 'table';

-- The registration this file made goes with it.
DROP DATABASE rmt_far;

PURGE DATABASE rmt_far;

SELECT count(*) FROM duckdb_databases() WHERE database_name = 'rmt_far';
