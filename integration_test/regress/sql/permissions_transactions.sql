\set VERBOSITY verbose
CREATE DATABASE perm_tx_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_transactions/db';
CREATE TABLE perm_tx_db.public.items (id BIGINT);
INSERT INTO perm_tx_db.public.items VALUES (1);
CREATE ROLE perm_tx_owner LOGIN PASSWORD 'owner-secret';
CREATE ROLE perm_tx_reader LOGIN PASSWORD 'reader-secret';
CREATE ROLE perm_tx_writer LOGIN PASSWORD 'writer-secret';
GRANT USAGE ON SCHEMA perm_tx_db.public TO perm_tx_reader;
GRANT USAGE ON SCHEMA perm_tx_db.public TO perm_tx_writer;
GRANT SELECT ON TABLE perm_tx_db.public.items TO perm_tx_reader;
GRANT INSERT ON TABLE perm_tx_db.public.items TO perm_tx_writer;
CREATE TABLE perm_tx_db.public.owned (id BIGINT);
ALTER TABLE perm_tx_db.public.owned OWNER TO perm_tx_owner;
BEGIN;
CREATE ROLE perm_tx_new;
ROLLBACK;
SELECT count(*) FROM pg_catalog.pg_roles WHERE rolname = 'perm_tx_new';
BEGIN;
ALTER ROLE perm_tx_reader PASSWORD 'tx-secret';
ROLLBACK;
BEGIN;
ALTER ROLE perm_tx_reader RENAME TO perm_tx_renamed;
ROLLBACK;
SELECT rolname FROM pg_catalog.pg_roles WHERE rolname LIKE 'perm_tx_%' ORDER BY rolname;
BEGIN;
DROP ROLE perm_tx_reader;
ROLLBACK;
BEGIN;
GRANT perm_tx_reader TO perm_tx_writer;
ROLLBACK;
SELECT count(*) FROM pg_catalog.pg_auth_members AS a JOIN pg_catalog.pg_roles AS m ON m.oid = a.member WHERE m.rolname = 'perm_tx_writer';
BEGIN;
GRANT UPDATE ON TABLE perm_tx_db.public.items TO perm_tx_reader;
ROLLBACK;
SELECT has_table_privilege('perm_tx_reader', 'perm_tx_db.public.items', 'UPDATE') AS reader_update;
BEGIN;
REVOKE SELECT ON TABLE perm_tx_db.public.items FROM perm_tx_reader;
ROLLBACK;
SELECT has_table_privilege('perm_tx_reader', 'perm_tx_db.public.items', 'SELECT') AS reader_select;
BEGIN;
ALTER TABLE perm_tx_db.public.items OWNER TO perm_tx_owner;
ROLLBACK;
SELECT has_table_privilege('perm_tx_owner', 'perm_tx_db.public.items', 'SELECT') AS owner_select;
BEGIN;
REASSIGN OWNED BY perm_tx_owner TO perm_tx_reader;
ROLLBACK;
BEGIN;
DROP OWNED BY perm_tx_owner;
ROLLBACK;
SELECT count(*) FROM perm_tx_db.public.owned;
\c - perm_tx_reader
BEGIN;
INSERT INTO perm_tx_db.public.items VALUES (2);
SELECT 1;
ROLLBACK;
SELECT count(*) FROM perm_tx_db.public.items;
PREPARE perm_tx_select AS SELECT count(*) FROM perm_tx_db.public.items;
EXECUTE perm_tx_select;
BEGIN;
EXECUTE perm_tx_select;
ROLLBACK;
EXECUTE perm_tx_select;
PREPARE perm_tx_cross AS SELECT count(*) FROM perm_tx_db.public.items;
BEGIN;
EXECUTE perm_tx_cross;
\! psql -X -q -U hyleon -d hyleon -c 'REVOKE USAGE ON SCHEMA perm_tx_db.public FROM perm_tx_reader'
EXECUTE perm_tx_cross;
SELECT 1;
ROLLBACK;
\! psql -X -q -U hyleon -d hyleon -c 'GRANT USAGE ON SCHEMA perm_tx_db.public TO perm_tx_reader'
EXECUTE perm_tx_cross;
\c - perm_tx_writer
BEGIN;
INSERT INTO perm_tx_db.public.items VALUES (2);
ROLLBACK;
\c - hyleon
SELECT count(*) FROM perm_tx_db.public.items;
\c - perm_tx_writer
BEGIN;
INSERT INTO perm_tx_db.public.items VALUES (2);
COMMIT;
\c - hyleon
SELECT count(*) FROM perm_tx_db.public.items;
\c - perm_tx_writer
BEGIN;
UPDATE perm_tx_db.public.items SET id = 3;
SELECT 1;
ROLLBACK;
\c - hyleon
DROP OWNED BY perm_tx_owner;
DROP ROLE perm_tx_reader;
DROP ROLE perm_tx_writer;
DROP ROLE perm_tx_owner;
DROP DATABASE perm_tx_db;
PURGE DATABASE perm_tx_db;
