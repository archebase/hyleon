\set VERBOSITY verbose

SELECT current_user, current_role, session_user, current_setting('is_superuser'), current_setting('session_authorization');

CREATE ROLE perm_plain;
CREATE ROLE perm_reader WITH LOGIN PASSWORD 'reader-secret';
CREATE ROLE perm_admin LOGIN SUPERUSER PASSWORD 'admin-secret';
CREATE ROLE perm_group;
CREATE ROLE perm_nested;
CREATE ROLE perm_member LOGIN;

DESCRIBE SELECT * FROM pg_catalog.pg_roles;
DESCRIBE SELECT * FROM pg_catalog.pg_user;
DESCRIBE SELECT * FROM pg_catalog.pg_group;
DESCRIBE SELECT * FROM pg_catalog.pg_auth_members;

SELECT rolname, oid > 0 AS has_oid, rolsuper, rolinherit, rolcreaterole, rolcreatedb, rolcanlogin, rolreplication, rolconnlimit, rolpassword, rolvaliduntil IS NULL AS no_validuntil, rolbypassrls, rolconfig IS NULL AS no_config, pg_get_userbyid(oid) = rolname AS userbyid_matches
FROM pg_catalog.pg_roles
WHERE rolname LIKE 'perm_%'
ORDER BY rolname;

SELECT pg_get_userbyid(0);

SELECT usename, usesysid = (SELECT oid FROM pg_catalog.pg_roles WHERE rolname = u.usename) AS id_matches, usecreatedb, usesuper, userepl, usebypassrls, passwd, valuntil IS NULL AS no_valuntil, useconfig IS NULL AS no_config
FROM pg_catalog.pg_user u
WHERE usename LIKE 'perm_%'
ORDER BY usename;

SELECT name, superuser, can_login, COALESCE(password_verifier, '') = '' AS no_password, COALESCE(password_verifier, '') LIKE 'SCRAM-SHA-256$%' AS has_scram
FROM __hyleon_role_list()
WHERE name LIKE 'perm_%'
ORDER BY name;

CREATE ROLE perm_admin;
CREATE ROLE perm_conflict LOGIN NOLOGIN;
CREATE ROLE perm_conflict SUPERUSER NOSUPERUSER;
CREATE ROLE perm_conflict PASSWORD 'a' PASSWORD 'b';
CREATE ROLE perm_conflict PASSWORD NULL;
ALTER ROLE perm_missing LOGIN;
ALTER ROLE perm_missing PASSWORD 'top-secret';
DROP ROLE perm_missing;

ALTER ROLE perm_plain LOGIN SUPERUSER PASSWORD 'plain-secret';
SELECT name, superuser, can_login, COALESCE(password_verifier, '') LIKE 'SCRAM-SHA-256$%' AS has_scram
FROM __hyleon_role_list()
WHERE name = 'perm_plain';

ALTER ROLE perm_plain NOLOGIN NOSUPERUSER PASSWORD NULL;
SELECT name, superuser, can_login, COALESCE(password_verifier, '') = '' AS no_password
FROM __hyleon_role_list()
WHERE name = 'perm_plain';

ALTER ROLE perm_plain;

GRANT perm_group TO perm_member;
GRANT perm_nested TO perm_group;
GRANT perm_member TO perm_group;
GRANT perm_group TO perm_group;
GRANT perm_group TO perm_missing;
GRANT perm_missing TO perm_member;

SELECT g.groname, g.grosysid = r.oid AS id_matches, g.grolist = (SELECT list_sort(list(m.oid)) FROM pg_catalog.pg_roles m WHERE m.rolname = CASE g.groname WHEN 'perm_group' THEN 'perm_member' ELSE 'perm_group' END) AS grolist_matches
FROM pg_catalog.pg_group g
JOIN pg_catalog.pg_roles r ON r.rolname = g.groname
WHERE g.groname IN ('perm_group', 'perm_nested')
ORDER BY g.groname;

SELECT r.rolname AS role_name, m.rolname AS member_name, gr.rolname AS grantor_name, a.admin_option, a.inherit_option, a.set_option, a.oid = l.id AS oid_matches
FROM pg_catalog.pg_auth_members a
JOIN pg_catalog.pg_roles r ON r.oid = a.roleid
JOIN pg_catalog.pg_roles m ON m.oid = a.member
JOIN pg_catalog.pg_roles gr ON gr.oid = a.grantor
LEFT JOIN __hyleon_role_member_list() l ON l.id = a.oid
WHERE r.rolname LIKE 'perm_%' OR m.rolname LIKE 'perm_%'
ORDER BY r.rolname, m.rolname;

CREATE DATABASE perm_roles_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_roles/db';
CREATE TABLE perm_roles_db.public.events AS SELECT * FROM (VALUES (1)) v(id);
GRANT USAGE ON SCHEMA perm_roles_db.public TO perm_group;
GRANT USAGE ON SCHEMA perm_roles_db.public TO perm_reader;
GRANT SELECT ON TABLE perm_roles_db.public.events TO perm_group;
\c - perm_member
SELECT count(*) FROM perm_roles_db.public.events;
\c - hyleon
REVOKE perm_group FROM perm_member;
\c - perm_member
SELECT count(*) FROM perm_roles_db.public.events;
\c - hyleon
GRANT perm_group TO perm_member;
\c - perm_member
SELECT count(*) FROM perm_roles_db.public.events;
\c - hyleon
REVOKE SELECT ON TABLE perm_roles_db.public.events FROM perm_group;
\c - perm_member
SELECT count(*) FROM perm_roles_db.public.events;
\c - hyleon

\c - perm_reader
SELECT current_user, current_role, session_user, current_setting('is_superuser'), current_setting('session_authorization');
CREATE ROLE perm_denied;
ALTER ROLE perm_plain NOLOGIN;
DROP ROLE perm_plain;
GRANT perm_group TO perm_reader;
REVOKE perm_group FROM perm_reader;
\c - perm_admin
SELECT current_user, current_role, session_user, current_setting('is_superuser'), current_setting('session_authorization');
\c - hyleon

CREATE USER perm_legacy;
DROP ROLE perm_reader CASCADE;
GRANT SELECT ON TABLE perm_roles_db.public.events TO perm_reader WITH GRANT OPTION;
REVOKE SELECT ON TABLE perm_roles_db.public.events FROM perm_reader CASCADE;
REVOKE GRANT OPTION FOR SELECT ON TABLE perm_roles_db.public.events FROM perm_reader;
GRANT SELECT ON ALL TABLES IN SCHEMA public TO perm_reader;
GRANT SELECT ON ALL SEQUENCES IN SCHEMA public TO perm_reader;
REVOKE SELECT ON ALL TABLES IN SCHEMA public FROM perm_reader;
GRANT perm_group TO perm_reader WITH ADMIN OPTION;
REVOKE ADMIN OPTION FOR perm_group FROM perm_reader;
ALTER DEFAULT PRIVILEGES FOR ROLE hyleon GRANT SELECT ON TABLES TO perm_reader;
ALTER DEFAULT PRIVILEGES IN SCHEMA public REVOKE SELECT ON TABLES FROM perm_reader;
SET ROLE perm_reader;
SET SESSION ROLE perm_reader;
SET ROLE 'perm_reader';
RESET ROLE;
CREATE POLICY perm_policy ON perm_roles_db.public.events USING (true);
ALTER POLICY perm_policy ON perm_roles_db.public.events USING (true);
DROP POLICY perm_policy ON perm_roles_db.public.events;
DROP POLICY IF EXISTS perm_policy ON perm_roles_db.public.events;
ALTER TABLE perm_roles_db.public.events ENABLE ROW LEVEL SECURITY;
ALTER TABLE perm_roles_db.public.events FORCE ROW LEVEL SECURITY;

ALTER DATABASE perm_roles_db OWNER TO perm_plain;
DROP ROLE perm_plain;
ALTER DATABASE perm_roles_db OWNER TO perm_group;
DROP ROLE perm_plain;
ALTER TABLE perm_roles_db.public.events OWNER TO perm_reader;
DROP ROLE perm_reader;
ALTER TABLE perm_roles_db.public.events OWNER TO hyleon;
DROP ROLE perm_reader;

DROP DATABASE perm_roles_db;
PURGE DATABASE perm_roles_db;
DROP ROLE perm_group;
DROP ROLE perm_nested;
DROP ROLE perm_member;
DROP ROLE perm_admin;
