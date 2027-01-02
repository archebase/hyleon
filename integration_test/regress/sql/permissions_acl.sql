\set VERBOSITY verbose

CREATE DATABASE perm_acl_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_acl/db';
CREATE TABLE perm_acl_db.public.events AS SELECT * FROM (VALUES (1,'one'),(2,'two'),(3,'three')) v(id,label);
CREATE TABLE perm_acl_db.public.audit (id BIGINT);
CREATE ROLE perm_acl_reader LOGIN;
CREATE ROLE perm_acl_writer LOGIN;
CREATE ROLE perm_acl_truncator LOGIN;
CREATE ROLE perm_acl_group;
CREATE ROLE perm_acl_member LOGIN;
CREATE ROLE perm_acl_owner LOGIN;
CREATE ROLE perm_acl_grantee LOGIN;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_writer;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_truncator;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_group;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_owner;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_grantee;

SELECT has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CONNECT') AS connect_before, has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CREATE') AS create_before;
GRANT CONNECT ON DATABASE perm_acl_db TO perm_acl_reader;
SELECT has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CONNECT') AS connect_after, has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CREATE') AS create_after;
\c - perm_acl_reader
CREATE SCHEMA perm_acl_db.reader_denied;
\c - hyleon
GRANT CREATE ON DATABASE perm_acl_db TO perm_acl_reader;
SELECT has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CONNECT') AS connect_granted, has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CREATE') AS create_granted;
\c - perm_acl_reader
CREATE SCHEMA perm_acl_db.reader_schema;
\c - hyleon
REVOKE CREATE ON DATABASE perm_acl_db FROM perm_acl_reader;
REVOKE CONNECT ON DATABASE perm_acl_db FROM perm_acl_reader;
SELECT has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CONNECT') AS connect_revoked, has_database_privilege('perm_acl_reader', 'perm_acl_db', 'CREATE') AS create_revoked;
\c - perm_acl_reader
CREATE SCHEMA perm_acl_db.reader_denied;
\c - hyleon

SELECT has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'USAGE') AS usage_before, has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'CREATE') AS create_before;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_reader;
GRANT CREATE ON SCHEMA perm_acl_db.public TO perm_acl_reader;
SELECT has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'USAGE') AS usage_granted, has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'CREATE') AS create_granted;
\c - perm_acl_reader
CREATE TABLE perm_acl_db.public.reader_table (id BIGINT);
\c - hyleon
REVOKE CREATE ON SCHEMA perm_acl_db.public FROM perm_acl_reader;
SELECT has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'USAGE') AS usage_after, has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'CREATE') AS create_after;
\c - perm_acl_reader
CREATE TABLE perm_acl_db.public.reader_denied (id BIGINT);
\c - hyleon
REVOKE USAGE ON SCHEMA perm_acl_db.public FROM perm_acl_reader;
SELECT has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'USAGE') AS usage_revoked, has_schema_privilege('perm_acl_reader', 'perm_acl_db.public', 'CREATE') AS create_revoked;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_reader;

GRANT SELECT ON TABLE perm_acl_db.public.events TO perm_acl_reader;
\c - perm_acl_reader
SELECT count(*) FROM perm_acl_db.public.events;
SELECT has_table_privilege('perm_acl_reader', 'perm_acl_db.public.events', 'SELECT') AS can_select, has_table_privilege('perm_acl_reader', 'perm_acl_db.public.events', 'INSERT') AS can_insert;
EXPLAIN SELECT count(*) FROM perm_acl_db.public.events \g /dev/null
\c - hyleon
REVOKE USAGE ON SCHEMA perm_acl_db.public FROM perm_acl_reader;
\c - perm_acl_reader
SELECT count(*) FROM perm_acl_db.public.events;
EXPLAIN SELECT count(*) FROM perm_acl_db.public.events;
\c - hyleon
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_reader;
\c - perm_acl_reader
INSERT INTO perm_acl_db.public.events VALUES (4, 'four');
UPDATE perm_acl_db.public.events SET label = 'changed' WHERE id = 1;
DELETE FROM perm_acl_db.public.events WHERE id = 2;
TRUNCATE TABLE perm_acl_db.public.events;
\c - hyleon
REVOKE SELECT ON TABLE perm_acl_db.public.events FROM perm_acl_reader;
\c - perm_acl_reader
SELECT count(*) FROM perm_acl_db.public.events;
EXPLAIN SELECT count(*) FROM perm_acl_db.public.events;
EXPLAIN ANALYZE SELECT count(*) FROM perm_acl_db.public.events;
\c - hyleon

GRANT INSERT, UPDATE, DELETE ON TABLE perm_acl_db.public.events TO perm_acl_writer;
\c - perm_acl_writer
SELECT has_table_privilege('perm_acl_writer', 'perm_acl_db.public.events', 'SELECT') AS can_select, has_table_privilege('perm_acl_writer', 'perm_acl_db.public.events', 'INSERT') AS can_insert, has_table_privilege('perm_acl_writer', 'perm_acl_db.public.events', 'UPDATE') AS can_update, has_table_privilege('perm_acl_writer', 'perm_acl_db.public.events', 'DELETE') AS can_delete, has_table_privilege('perm_acl_writer', 'perm_acl_db.public.events', 'TRUNCATE') AS can_truncate;
INSERT INTO perm_acl_db.public.events SELECT * FROM (VALUES (4,'four')) v(id,label);
UPDATE perm_acl_db.public.events SET label = 'edited' WHERE id = 4;
DELETE FROM perm_acl_db.public.events WHERE id = 4;
SELECT count(*) FROM perm_acl_db.public.events;
TRUNCATE TABLE perm_acl_db.public.events;
\c - hyleon
SELECT count(*) FROM perm_acl_db.public.events;

GRANT TRUNCATE ON TABLE perm_acl_db.public.events TO perm_acl_truncator;
\c - perm_acl_truncator
SELECT has_table_privilege('perm_acl_truncator', 'perm_acl_db.public.events', 'TRUNCATE') AS can_truncate, has_table_privilege('perm_acl_truncator', 'perm_acl_db.public.events', 'DELETE') AS can_delete;
DELETE FROM perm_acl_db.public.events;
TRUNCATE TABLE perm_acl_db.public.events;
\c - hyleon
SELECT count(*) FROM perm_acl_db.public.events;
INSERT INTO perm_acl_db.public.events SELECT * FROM (VALUES (1,'one'),(2,'two')) v(id,label);
REVOKE TRUNCATE ON TABLE perm_acl_db.public.events FROM perm_acl_truncator;
GRANT DELETE ON TABLE perm_acl_db.public.events TO perm_acl_truncator;
\c - perm_acl_truncator
TRUNCATE TABLE perm_acl_db.public.events;
DELETE FROM perm_acl_db.public.events;
\c - hyleon
INSERT INTO perm_acl_db.public.events SELECT * FROM (VALUES (1,'one'),(2,'two')) v(id,label);
SELECT count(*) FROM perm_acl_db.public.events;

GRANT SELECT ON TABLE perm_acl_db.public.events TO perm_acl_group;
GRANT perm_acl_group TO perm_acl_member;
\c - perm_acl_member
SELECT count(*) FROM perm_acl_db.public.events;
\c - hyleon
REVOKE perm_acl_group FROM perm_acl_member;
\c - perm_acl_member
SELECT count(*) FROM perm_acl_db.public.events;
\c - hyleon
GRANT perm_acl_group TO perm_acl_member;
REVOKE SELECT ON TABLE perm_acl_db.public.events FROM perm_acl_group;
\c - perm_acl_member
SELECT count(*) FROM perm_acl_db.public.events;
\c - hyleon
GRANT perm_acl_member TO perm_acl_group;

ALTER TABLE perm_acl_db.public.events OWNER TO perm_acl_owner;
\c - perm_acl_owner
SELECT count(*) FROM perm_acl_db.public.events;
GRANT SELECT ON TABLE perm_acl_db.public.events TO perm_acl_grantee;
\c - perm_acl_grantee
SELECT count(*) FROM perm_acl_db.public.events;
SELECT has_table_privilege('perm_acl_grantee', 'perm_acl_db.public.events', 'SELECT') AS can_select, has_table_privilege('perm_acl_grantee', 'perm_acl_db.public.events', 'INSERT') AS can_insert;
\c - perm_acl_owner
ATTACH '/tmp/hyleon-pg-regress/scratch/permissions_acl/stolen' AS perm_stolen (TYPE LANCE);
LOAD httpfs;
CREATE SECRET perm_secret (TYPE S3, KEY_ID 'key-id', SECRET 'secret');
SET GLOBAL hyleon_metadata_backend = 'duckdb';
SET GLOBAL temp_directory = '/tmp/hyleon-pg-regress/scratch/permissions_acl/tmp';
SET enable_macros = false;
SET GLOBAL enable_external_access = false;
SET active_grammar_extensions = ['hyleon'];
COPY (SELECT 1) TO '/tmp/hyleon-pg-regress/scratch/permissions_acl/out.csv' (FORMAT CSV);
CREATE VIEW perm_view AS SELECT 1 AS x;
CREATE SEQUENCE perm_seq;
CREATE MACRO perm_macro() AS 1;
CREATE TRIGGER perm_trigger AFTER INSERT ON perm_acl_db.public.events FOR EACH STATEMENT INSERT INTO perm_acl_db.public.audit VALUES (1);
SELECT * FROM glob('*');
\c - perm_acl_grantee
SELECT rolname, rolpassword FROM pg_catalog.pg_roles WHERE rolname = 'perm_acl_grantee';
SELECT count(*) > 0 AS can_read_relations FROM pg_catalog.pg_relations;
SELECT count(*) > 0 AS can_read_namespaces FROM pg_catalog.pg_namespace;
\c - hyleon
CREATE ROLE perm_acl_reader;
GRANT ALL ON TABLE perm_acl_db.public.events TO perm_acl_reader;
GRANT FOO ON TABLE perm_acl_db.public.events TO perm_acl_reader;
GRANT SELECT ON DATABASE perm_acl_db TO perm_acl_reader;
DROP ROLE perm_acl_owner;

CREATE ROLE perm_acl_demoted LOGIN SUPERUSER PASSWORD 'demoted-secret';
\c - perm_acl_demoted
ALTER ROLE CURRENT_USER NOSUPERUSER;
COPY (SELECT 1) TO '/tmp/hyleon-pg-regress/scratch/permissions_acl/out.csv' (FORMAT CSV);
SET allow_system_table_mods = 'on';
SET GLOBAL threads = 1;
RESET GLOBAL threads;
\c - hyleon
DROP ROLE perm_acl_demoted;

CREATE ROLE perm_acl_copy_writer LOGIN;
CREATE ROLE perm_acl_copy_reader LOGIN;
GRANT CONNECT ON DATABASE perm_acl_db TO perm_acl_copy_writer;
GRANT CONNECT ON DATABASE perm_acl_db TO perm_acl_copy_reader;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_copy_writer;
GRANT USAGE ON SCHEMA perm_acl_db.public TO perm_acl_copy_reader;
GRANT INSERT ON TABLE perm_acl_db.public.events TO perm_acl_copy_writer;
GRANT SELECT ON TABLE perm_acl_db.public.events TO perm_acl_copy_reader;
\c - perm_acl_copy_writer
COPY perm_acl_db.public.events (id, label) FROM STDIN;
10	from_copy
\.
\c - perm_acl_copy_reader
COPY perm_acl_db.public.events (id, label) FROM STDIN;
\.
PRAGMA import_database('/tmp/hyleon-pg-regress/scratch/permissions_acl/missing_import');
IMPORT DATABASE '/tmp/hyleon-pg-regress/scratch/permissions_acl/missing_import';
COPY FROM DATABASE perm_acl_db TO perm_acl_copy_target;
PRAGMA add_parquet_key('k', '0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef');
PRAGMA enable_checkpoint_on_shutdown;
PRAGMA table_info('perm_acl_db.public.events');
\c - hyleon
SELECT count(*) FROM perm_acl_db.public.events WHERE id = 10 AND label = 'from_copy';
DROP ROLE perm_acl_copy_writer;
DROP ROLE perm_acl_copy_reader;

DROP DATABASE perm_acl_db;
PURGE DATABASE perm_acl_db;
DROP ROLE perm_acl_reader;
DROP ROLE perm_acl_writer;
DROP ROLE perm_acl_truncator;
DROP ROLE perm_acl_grantee;
DROP ROLE perm_acl_member;
DROP ROLE perm_acl_group;
DROP ROLE perm_acl_owner;
