-- Table, schema, index, column and comment DDL commits with the transaction that runs it:
-- ROLLBACK leaves no dataset version, registry row or catalog entry behind. Catalog-level,
-- lifecycle and maintenance DDL stays autocommit-only.

CREATE DATABASE ds_tx LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_ddl_transaction/ds_tx';

CREATE TABLE ds_tx.public.t (a BIGINT);

INSERT INTO ds_tx.public.t VALUES (1);

CREATE SCHEMA ds_tx.staging;

CREATE INDEX committed_idx ON ds_tx.public.t USING BTREE (a) \g /dev/null

CREATE TABLE ds_tx.public.tombstoned (a BIGINT);

DROP TABLE ds_tx.public.tombstoned;

\set VERBOSITY sqlstate

BEGIN TRANSACTION;

CREATE TABLE ds_tx.public.tx (a BIGINT);

INSERT INTO ds_tx.public.tx VALUES (1);

SELECT count(*) FROM ds_tx.public.tx;

ROLLBACK;

SELECT count(*) FROM ds_tx.public.tx;

BEGIN TRANSACTION;

CREATE TABLE ds_tx.public.tx_committed (a BIGINT);

INSERT INTO ds_tx.public.tx_committed VALUES (2);

COMMIT;

SELECT count(*) FROM ds_tx.public.tx_committed;

BEGIN TRANSACTION;

DROP TABLE ds_tx.public.tx_committed;

SELECT count(*) FROM ds_tx.public.tx_committed;

ROLLBACK;

SELECT count(*) FROM ds_tx.public.tx_committed;

BEGIN TRANSACTION;

DROP TABLE ds_tx.public.tx_committed;

COMMIT;

SELECT count(*) FROM ds_tx.public.tx_committed;

BEGIN TRANSACTION;

CREATE TABLE ds_tx.public.tx AS SELECT 1 AS a;

SELECT count(*) FROM ds_tx.public.tx;

ROLLBACK;

SELECT count(*) FROM ds_tx.public.tx;

BEGIN TRANSACTION;

CREATE TABLE ds_tx.public.tx AS SELECT 1 AS a;

COMMIT;

SELECT count(*) FROM ds_tx.public.tx;

BEGIN TRANSACTION;

CREATE SCHEMA ds_tx.other;

CREATE TABLE ds_tx.other.x (a BIGINT);

INSERT INTO ds_tx.other.x VALUES (5);

ROLLBACK;

SELECT count(*) FROM ds_tx.other.x;

SELECT count(*) FROM information_schema.schemata
WHERE catalog_name = 'ds_tx' AND schema_name = 'other';

BEGIN TRANSACTION;

CREATE SCHEMA ds_tx.other;

CREATE TABLE ds_tx.other.x (a BIGINT);

INSERT INTO ds_tx.other.x VALUES (5);

COMMIT;

SELECT count(*) FROM ds_tx.other.x;

BEGIN TRANSACTION;

DROP SCHEMA ds_tx.other;

SELECT count(*) FROM ds_tx.other.x;

ROLLBACK;

SELECT count(*) FROM ds_tx.other.x;

BEGIN TRANSACTION;

DROP SCHEMA ds_tx.other;

COMMIT;

SELECT count(*) FROM information_schema.schemata
WHERE catalog_name = 'ds_tx' AND schema_name = 'other';

BEGIN TRANSACTION;

DROP SCHEMA ds_tx.staging;

ROLLBACK;

SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'schema' AND catalog_name = 'ds_tx' AND schema_name = 'staging'
  AND state = 'live';

BEGIN TRANSACTION;

DROP DATABASE ds_tx;

ROLLBACK;

BEGIN TRANSACTION;

CREATE DATABASE dsx_tx LOCATION '/tmp/hyleon-pg-regress/scratch/catalog_ddl_transaction/dsx_tx';

ROLLBACK;

SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'dsx_tx';

BEGIN TRANSACTION;

RESTORE TABLE ds_tx.public.tombstoned;

ROLLBACK;

BEGIN TRANSACTION;

PURGE TABLE ds_tx.public.tombstoned;

ROLLBACK;

SELECT state FROM pg_catalog.pg_relations
WHERE object_type = 'table' AND catalog_name = 'ds_tx' AND object_name = 'tombstoned';

BEGIN TRANSACTION;

CREATE INDEX tx_idx ON ds_tx.public.t USING BTREE (a) \g /dev/null

ROLLBACK;

SELECT index_name FROM pg_catalog.hyleon_index
WHERE catalog_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't'
ORDER BY index_name;

BEGIN TRANSACTION;

CREATE INDEX tx_idx ON ds_tx.public.t USING BTREE (a) \g /dev/null

COMMIT;

SELECT index_name FROM pg_catalog.hyleon_index
WHERE catalog_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't'
ORDER BY index_name;

BEGIN TRANSACTION;

DROP INDEX tx_idx;

ROLLBACK;

SELECT index_name FROM pg_catalog.hyleon_index
WHERE catalog_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't'
ORDER BY index_name;

BEGIN TRANSACTION;

DROP INDEX tx_idx;

COMMIT;

SELECT index_name FROM pg_catalog.hyleon_index
WHERE catalog_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't'
ORDER BY index_name;

BEGIN TRANSACTION;

CREATE INDEX committed_idx WITH (mode = 'append') \g /dev/null

ROLLBACK;

SELECT index_name FROM pg_catalog.hyleon_index
WHERE catalog_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't'
ORDER BY index_name;

BEGIN TRANSACTION;

ALTER TABLE ds_tx.public.t ADD COLUMN b BIGINT;

INSERT INTO ds_tx.public.t (a, b) VALUES (2, 3);

SELECT count(*) FROM ds_tx.public.t;

ROLLBACK;

SELECT count(*) FROM ds_tx.public.t;

USE ds_tx;

SELECT count(*) FROM information_schema.columns
WHERE table_catalog = 'ds_tx' AND table_schema = 'public' AND table_name = 't'
  AND column_name = 'b';

BEGIN TRANSACTION;

ALTER TABLE ds_tx.public.t ADD COLUMN b BIGINT;

COMMIT;

SELECT count(*) FROM information_schema.columns
WHERE table_catalog = 'ds_tx' AND table_schema = 'public' AND table_name = 't'
  AND column_name = 'b';

BEGIN TRANSACTION;

COMMENT ON TABLE ds_tx.public.t IS 'in a transaction';

ROLLBACK;

SELECT comment FROM duckdb_tables()
WHERE database_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't';

BEGIN TRANSACTION;

COMMENT ON TABLE ds_tx.public.t IS 'kept';

COMMIT;

SELECT comment FROM duckdb_tables()
WHERE database_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't';

BEGIN TRANSACTION;

ANALYZE TABLE ds_tx.public.t;

ROLLBACK;

BEGIN TRANSACTION;

OPTIMIZE TABLE ds_tx.public.t;

ROLLBACK;

BEGIN TRANSACTION;

VACUUM TABLE ds_tx.public.t WITH (older_than_seconds = 0);

ROLLBACK;

\set VERBOSITY default

SELECT count(*) FROM ds_tx.public.t;

SELECT count(*) FROM pg_catalog.pg_relations
WHERE object_type = 'schema' AND catalog_name = 'ds_tx' AND schema_name = 'staging'
  AND state = 'live';

SELECT index_name, index_type, columns FROM pg_catalog.hyleon_index
WHERE catalog_name = 'ds_tx' AND schema_name = 'public' AND table_name = 't'
ORDER BY index_name;

CREATE TABLE ds_tx.public.plain (a BIGINT);

INSERT INTO ds_tx.public.plain VALUES (2);

DROP TABLE ds_tx.public.plain;

DROP SCHEMA ds_tx.staging;

PURGE SCHEMA ds_tx.staging;

DROP TABLE IF EXISTS ds_tx.public.tombstoned;

PURGE TABLE ds_tx.public.tombstoned;

USE hyleon;

DROP DATABASE ds_tx;

PURGE DATABASE ds_tx;
