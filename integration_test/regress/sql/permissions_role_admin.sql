\set VERBOSITY verbose
CREATE DATABASE perm_admin_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_role_admin/db';
CREATE TABLE perm_admin_db.public.events AS SELECT * FROM (VALUES (1,'one'),(2,'two')) v(id,label);
CREATE SCHEMA perm_admin_db.owned_schema;
CREATE TABLE perm_admin_db.owned_schema.owned_table AS SELECT 1::BIGINT AS id;
CREATE ROLE perm_admin_user LOGIN PASSWORD 'user-secret';
CREATE ROLE perm_admin_other LOGIN PASSWORD 'other-secret';
CREATE ROLE perm_admin_grantee LOGIN PASSWORD 'grantee-secret';
CREATE ROLE perm_admin_group;
GRANT USAGE ON SCHEMA perm_admin_db.public TO perm_admin_user;
GRANT USAGE ON SCHEMA perm_admin_db.public TO perm_admin_other;
GRANT USAGE ON SCHEMA perm_admin_db.public TO perm_admin_grantee;
GRANT SELECT ON TABLE perm_admin_db.public.events TO perm_admin_user;
\c - perm_admin_user
SELECT current_user, current_role;
ALTER ROLE perm_admin_user PASSWORD 'self-one';
ALTER ROLE CURRENT_USER PASSWORD 'self-two';
ALTER ROLE perm_admin_user NOLOGIN;
ALTER ROLE perm_admin_user SUPERUSER;
ALTER ROLE perm_admin_user PASSWORD NULL;
ALTER ROLE perm_admin_user PASSWORD '';
ALTER ROLE perm_admin_other PASSWORD 'other-two';
ALTER ROLE perm_admin_other RENAME TO perm_admin_nope;
REASSIGN OWNED BY perm_admin_user TO perm_admin_other;
DROP OWNED BY perm_admin_user;
DROP ROLE perm_admin_group;
REASSIGN OWNED BY CURRENT_USER TO perm_admin_other;
DROP OWNED BY CURRENT_USER;
\c - hyleon
SELECT name, superuser, can_login, COALESCE(password_verifier, '') LIKE 'SCRAM-SHA-256$%' AS has_scram FROM __hyleon_role_list() WHERE name = 'perm_admin_user';
ALTER ROLE perm_admin_user RENAME TO perm_admin_renamed;
SELECT rolname FROM pg_catalog.pg_roles WHERE rolname LIKE 'perm_admin%' ORDER BY rolname;
ALTER ROLE perm_admin_renamed RENAME TO perm_admin_other;
ALTER ROLE perm_admin_missing RENAME TO perm_admin_missing2;
SELECT has_table_privilege('perm_admin_renamed', 'perm_admin_db.public.events', 'SELECT') AS renamed_keeps_select;
CREATE TABLE perm_admin_db.public.owner_table (id BIGINT);
ALTER TABLE perm_admin_db.public.owner_table OWNER TO perm_admin_renamed;
\c - perm_admin_renamed
SELECT count(*) FROM perm_admin_db.public.events;
SELECT count(*) FROM perm_admin_db.public.owner_table;
\c - hyleon
REVOKE USAGE ON SCHEMA perm_admin_db.public FROM perm_admin_renamed;
\c - perm_admin_renamed
SELECT count(*) FROM perm_admin_db.public.events;
SELECT count(*) FROM perm_admin_db.public.owner_table;
INSERT INTO perm_admin_db.public.owner_table VALUES (1);
DROP TABLE perm_admin_db.public.owner_table;
\c - hyleon
GRANT USAGE ON SCHEMA perm_admin_db.public TO perm_admin_renamed;
\c - perm_admin_renamed
SELECT count(*) FROM perm_admin_db.public.owner_table;
DROP TABLE perm_admin_db.public.owner_table;
\c - hyleon
ALTER DATABASE perm_admin_db OWNER TO perm_admin_renamed;
ALTER SCHEMA perm_admin_db.owned_schema OWNER TO perm_admin_renamed;
ALTER TABLE perm_admin_db.owned_schema.owned_table OWNER TO perm_admin_renamed;
ALTER TABLE perm_admin_db.public.events OWNER TO perm_admin_renamed;
\c - perm_admin_renamed
GRANT SELECT ON TABLE perm_admin_db.public.events TO perm_admin_other;
GRANT USAGE ON SCHEMA perm_admin_db.owned_schema TO perm_admin_other;
GRANT SELECT ON TABLE perm_admin_db.owned_schema.owned_table TO perm_admin_other;
GRANT SELECT ON TABLE perm_admin_db.public.events TO perm_admin_grantee;
\c - hyleon
REASSIGN OWNED BY perm_admin_renamed TO perm_admin_other;
\c - perm_admin_renamed
SELECT count(*) FROM perm_admin_db.public.events;
SELECT count(*) FROM perm_admin_db.owned_schema.owned_table;
\c - perm_admin_other
SELECT count(*) FROM perm_admin_db.public.events;
SELECT count(*) FROM perm_admin_db.owned_schema.owned_table;
\c - hyleon
DROP ROLE perm_admin_renamed;
CREATE ROLE perm_admin_disposed LOGIN PASSWORD 'disposed-secret';
CREATE ROLE perm_admin_receiver LOGIN PASSWORD 'receiver-secret';
GRANT USAGE ON SCHEMA perm_admin_db.public TO perm_admin_disposed;
GRANT USAGE ON SCHEMA perm_admin_db.public TO perm_admin_receiver;
CREATE TABLE perm_admin_db.public.disposable (id BIGINT);
INSERT INTO perm_admin_db.public.disposable VALUES (1);
ALTER TABLE perm_admin_db.public.disposable OWNER TO perm_admin_disposed;
SELECT count(*) > 0 AS disposable_files_before FROM glob('/tmp/hyleon-pg-regress/scratch/permissions_role_admin/db/disposable.lance/**');
GRANT SELECT ON TABLE perm_admin_db.public.events TO perm_admin_receiver;
\c - perm_admin_disposed
GRANT SELECT ON TABLE perm_admin_db.public.disposable TO perm_admin_receiver;
SELECT count(*) FROM perm_admin_db.public.disposable;
\c - perm_admin_receiver
SELECT count(*) FROM perm_admin_db.public.events;
SELECT count(*) FROM perm_admin_db.public.disposable;
\c - hyleon
DROP OWNED BY perm_admin_receiver;
SELECT rolname FROM pg_catalog.pg_roles WHERE rolname = 'perm_admin_receiver';
SELECT has_table_privilege('perm_admin_receiver', 'perm_admin_db.public.events', 'SELECT') AS receiver_kept_select;
\c - perm_admin_receiver
SELECT count(*) FROM perm_admin_db.public.events;
\c - hyleon
DROP OWNED BY perm_admin_disposed;
SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/permissions_role_admin/db/disposable.lance/**') AS disposable_files_after;
SELECT count(*) FROM perm_admin_db.public.disposable;
DROP ROLE perm_admin_disposed;
DROP ROLE perm_admin_receiver;
DROP OWNED BY perm_admin_missing;
REASSIGN OWNED BY perm_admin_missing TO perm_admin_other;
CREATE DATABASE perm_admin_owned_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_role_admin/owned';
CREATE ROLE perm_admin_dbowner LOGIN PASSWORD 'dbowner-secret';
ALTER DATABASE perm_admin_owned_db OWNER TO perm_admin_dbowner;
DROP OWNED BY perm_admin_dbowner;
SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'perm_admin_owned_db';
DROP ROLE perm_admin_dbowner;
REASSIGN OWNED BY perm_admin_dbowner TO hyleon;
DROP ROLE perm_admin_dbowner;
DROP DATABASE perm_admin_owned_db;
PURGE DATABASE perm_admin_owned_db;
CREATE ROLE perm_admin_schemaowner LOGIN PASSWORD 'schemaowner-secret';
CREATE SCHEMA perm_admin_db.s_drop;
CREATE TABLE perm_admin_db.s_drop.t AS SELECT 1::BIGINT AS id;
ALTER SCHEMA perm_admin_db.s_drop OWNER TO perm_admin_schemaowner;
ALTER TABLE perm_admin_db.s_drop.t OWNER TO perm_admin_schemaowner;
DROP OWNED BY perm_admin_schemaowner;
SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname = 's_drop';
CREATE SCHEMA perm_admin_db.s_drop;
DROP ROLE perm_admin_schemaowner;
CREATE ROLE perm_admin_default_owner LOGIN PASSWORD 'default-secret';
CREATE SCHEMA perm_admin_default_schema;
CREATE TABLE perm_admin_default_schema.t (id BIGINT);
ALTER SCHEMA perm_admin_default_schema OWNER TO perm_admin_default_owner;
ALTER TABLE perm_admin_default_schema.t OWNER TO perm_admin_default_owner;
DROP OWNED BY perm_admin_default_owner;
SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname = 'perm_admin_default_schema';
SELECT count(*) FROM perm_admin_default_schema.t;
DROP ROLE perm_admin_default_owner;
CREATE ROLE perm_admin_boss LOGIN SUPERUSER PASSWORD 'boss-secret';
CREATE ROLE perm_admin_target LOGIN PASSWORD 'target-secret';
\c - perm_admin_boss
CREATE SCHEMA perm_admin_boss_drop;
CREATE TABLE perm_admin_boss_drop.t (id BIGINT);
DROP OWNED BY CURRENT_USER;
SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname = 'perm_admin_boss_drop';
CREATE SCHEMA perm_admin_boss_drop2;
CREATE TABLE perm_admin_boss_drop2.t (id BIGINT);
DROP OWNED BY SESSION_USER;
SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname = 'perm_admin_boss_drop2';
CREATE SCHEMA perm_admin_boss_keep;
CREATE TABLE perm_admin_boss_keep.t (id BIGINT);
REASSIGN OWNED BY CURRENT_USER TO perm_admin_target;
GRANT perm_admin_group TO perm_admin_target;
REASSIGN OWNED BY SESSION_USER TO perm_admin_target;
\c - hyleon
SELECT r.rolname AS role_name, m.rolname AS member_name, g.rolname AS grantor_name FROM pg_catalog.pg_auth_members AS a JOIN pg_catalog.pg_roles AS r ON r.oid = a.roleid JOIN pg_catalog.pg_roles AS m ON m.oid = a.member JOIN pg_catalog.pg_roles AS g ON g.oid = a.grantor WHERE m.rolname = 'perm_admin_target';
SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname = 'perm_admin_boss_keep';
\c - perm_admin_target
SELECT count(*) FROM perm_admin_boss_keep.t;
\c - hyleon
DROP OWNED BY perm_admin_target;
SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname = 'perm_admin_boss_keep';
DROP ROLE perm_admin_boss;
DROP DATABASE perm_admin_db;
PURGE DATABASE perm_admin_db;
DROP ROLE perm_admin_group;
DROP ROLE perm_admin_target;
DROP ROLE perm_admin_other;
DROP ROLE perm_admin_grantee;
