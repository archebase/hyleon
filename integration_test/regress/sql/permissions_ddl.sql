\set VERBOSITY verbose

CREATE DATABASE perm_ddl_db LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_ddl/db';
CREATE ROLE perm_ddl_alice LOGIN;
CREATE ROLE perm_ddl_bob LOGIN;
CREATE ROLE perm_ddl_owner LOGIN;

\c - perm_ddl_alice
CREATE DATABASE perm_ddl_denied LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_ddl/denied';
DROP DATABASE perm_ddl_db;
RESTORE DATABASE perm_ddl_db;
PURGE DATABASE perm_ddl_db;
CREATE SCHEMA perm_ddl_db.s_alice;
\c - hyleon
GRANT CREATE ON DATABASE perm_ddl_db TO perm_ddl_alice;
\c - perm_ddl_alice
CREATE SCHEMA perm_ddl_db.s_owner;
CREATE TABLE perm_ddl_db.s_owner.t_alice (id BIGINT);
CREATE TABLE perm_ddl_db.s_owner.t_ctas AS SELECT 1::BIGINT AS id;
GRANT USAGE ON SCHEMA perm_ddl_db.s_owner TO perm_ddl_bob;
GRANT USAGE ON SCHEMA perm_ddl_db.s_owner TO perm_ddl_owner;
\c - perm_ddl_bob
CREATE SCHEMA perm_ddl_db.s_bob;
CREATE TABLE perm_ddl_db.s_owner.t_bob (id BIGINT);
CREATE TABLE perm_ddl_db.s_owner.t_bob_denied_ctas AS SELECT 2::BIGINT AS id;
ALTER DATABASE perm_ddl_db OWNER TO perm_ddl_bob;
\c - hyleon
GRANT CREATE ON SCHEMA perm_ddl_db.s_owner TO perm_ddl_bob;
\c - perm_ddl_bob
CREATE TABLE perm_ddl_db.s_owner.t_bob (id BIGINT);
CREATE TABLE perm_ddl_db.s_owner.t_bob_ctas AS SELECT 2::BIGINT AS id;
ALTER TABLE perm_ddl_db.s_owner.t_alice RENAME TO t_stolen;
DROP TABLE perm_ddl_db.s_owner.t_alice;
CREATE INDEX perm_ddl_idx ON perm_ddl_db.s_owner.t_alice USING BTREE (id);
OPTIMIZE TABLE perm_ddl_db.s_owner.t_alice;
VACUUM TABLE perm_ddl_db.s_owner.t_alice;
ANALYZE TABLE perm_ddl_db.s_owner.t_alice;
ALTER SCHEMA perm_ddl_db.s_owner OWNER TO perm_ddl_bob;
ALTER TABLE perm_ddl_db.s_owner.t_alice OWNER TO perm_ddl_bob;
\c - perm_ddl_alice
CREATE INDEX perm_ddl_idx ON perm_ddl_db.s_owner.t_alice USING BTREE (id) \g /dev/null
ANALYZE TABLE perm_ddl_db.s_owner.t_alice \g /dev/null
OPTIMIZE TABLE perm_ddl_db.s_owner.t_alice \g /dev/null
VACUUM TABLE perm_ddl_db.s_owner.t_alice WITH (older_than_seconds = 0) \g /dev/null
ALTER TABLE perm_ddl_db.s_owner.t_alice RENAME TO t_renamed;
ALTER TABLE perm_ddl_db.s_owner.t_renamed ADD COLUMN note VARCHAR;
GRANT SELECT ON TABLE perm_ddl_db.s_owner.t_renamed TO perm_ddl_bob;
ALTER TABLE perm_ddl_db.s_owner.t_renamed OWNER TO perm_ddl_owner;
\c - perm_ddl_bob
SELECT count(*) FROM perm_ddl_db.s_owner.t_renamed;
ALTER TABLE perm_ddl_db.s_owner.t_renamed ADD COLUMN blocked VARCHAR;
DROP TABLE perm_ddl_db.s_owner.t_renamed;
DROP INDEX perm_ddl_idx;
ALTER TABLE perm_ddl_db.s_owner.t_renamed OWNER TO perm_ddl_bob;
\c - perm_ddl_alice
ALTER SCHEMA perm_ddl_db.s_owner OWNER TO perm_ddl_bob;
\c - hyleon
ALTER DATABASE perm_ddl_db OWNER TO perm_ddl_alice;
\c - perm_ddl_alice
ALTER DATABASE perm_ddl_db OWNER TO perm_ddl_owner;
\c - perm_ddl_owner
CREATE SCHEMA perm_ddl_db.owner_schema;
DROP DATABASE perm_ddl_db;
CREATE DATABASE perm_ddl_denied LOCATION '/tmp/hyleon-pg-regress/scratch/permissions_ddl/denied';
RESTORE DATABASE perm_ddl_db;
PURGE DATABASE perm_ddl_db;
\c - hyleon
CREATE SCHEMA perm_ddl_db.s_life;
CREATE TABLE perm_ddl_db.s_life.t (id BIGINT);
ALTER SCHEMA perm_ddl_db.s_life OWNER TO perm_ddl_alice;
\c - perm_ddl_alice
DROP SCHEMA perm_ddl_db.s_life;
\c - hyleon
DROP SCHEMA perm_ddl_db.s_life;
\c - perm_ddl_alice
RESTORE SCHEMA perm_ddl_db.s_life;
PURGE SCHEMA perm_ddl_db.s_life;
\c - hyleon
RESTORE SCHEMA perm_ddl_db.s_life;
DROP SCHEMA perm_ddl_db.s_life;
PURGE SCHEMA perm_ddl_db.s_life;
\c - perm_ddl_owner
DROP TABLE perm_ddl_db.s_owner.t_renamed;
\c - perm_ddl_bob
RESTORE TABLE perm_ddl_db.s_owner.t_renamed;
PURGE TABLE perm_ddl_db.s_owner.t_renamed;
\c - perm_ddl_owner
RESTORE TABLE perm_ddl_db.s_owner.t_renamed;
DROP TABLE perm_ddl_db.s_owner.t_renamed;
\c - perm_ddl_bob
PURGE TABLE perm_ddl_db.s_owner.t_renamed;
\c - perm_ddl_owner
PURGE TABLE perm_ddl_db.s_owner.t_renamed;
\c - hyleon
CREATE TABLE hyleon_ro.public.perm_ro_table (id BIGINT);
CREATE SCHEMA hyleon_ro.perm_ro_schema;
\c - perm_ddl_bob
CREATE TABLE hyleon_ro.public.perm_ro_table (id BIGINT);
CREATE SCHEMA hyleon_ro.perm_ro_schema;
\c - hyleon
DROP DATABASE perm_ddl_db;
PURGE DATABASE perm_ddl_db;
DROP ROLE perm_ddl_alice;
DROP ROLE perm_ddl_bob;
DROP ROLE perm_ddl_owner;
