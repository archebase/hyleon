-- ALTER TABLE on a table whose rows still live in uncompacted MemWAL generations: the standard
-- forms run inside an explicit transaction and roll back without losing those rows, and an
-- autocommit ALTER keeps only the rows its own snapshot can see.

PRAGMA threads=2;

CREATE DATABASE mw_alter LOCATION '/tmp/hyleon-pg-regress/scratch/mem_wal_alter_transaction/mw_alter';

CREATE TABLE mw_alter.public.mw_tx (id BIGINT PRIMARY KEY, v BIGINT);

INSERT INTO mw_alter.public.mw_tx VALUES (1, 10), (2, 20);

SELECT id, v FROM mw_alter.public.mw_tx ORDER BY id;

\set VERBOSITY sqlstate

BEGIN TRANSACTION;

ALTER TABLE mw_alter.public.mw_tx ADD COLUMN tag VARCHAR;

SELECT id, v, tag FROM mw_alter.public.mw_tx ORDER BY id;

ROLLBACK;

SELECT id, v FROM mw_alter.public.mw_tx ORDER BY id;

SELECT column_name FROM duckdb_columns()
WHERE database_name = 'mw_alter' AND schema_name = 'public' AND table_name = 'mw_tx'
ORDER BY column_name;

BEGIN TRANSACTION;

ALTER TABLE mw_alter.public.mw_tx ADD COLUMN tag VARCHAR;

INSERT INTO mw_alter.public.mw_tx (id, v, tag) VALUES (3, 30, 'c');

COMMIT;

SELECT id, v, tag FROM mw_alter.public.mw_tx ORDER BY id;

BEGIN TRANSACTION;

ALTER TABLE mw_alter.public.mw_tx RENAME COLUMN v TO value;

SELECT id, value, tag FROM mw_alter.public.mw_tx ORDER BY id;

ROLLBACK;

SELECT id, v, tag FROM mw_alter.public.mw_tx ORDER BY id;

\set VERBOSITY default

DROP TABLE mw_alter.public.mw_tx;

DROP DATABASE mw_alter;

PURGE DATABASE mw_alter;
