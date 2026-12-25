-- Statements the new lifecycle replaced are gone: the old spellings are syntax errors (42601), the
-- schema CASCADE branch is rejected instead of deleting a subtree the caller did not name, and an
-- index is a catalog object of a registry-backed table rather than a dataset-path statement.

\set VERBOSITY sqlstate

-- CREATE DATABASE names a LOCATION and puts options in WITH; PATH and positional READ ONLY or
-- ENDPOINT are not part of the statement any more.
CREATE DATABASE grammar_path PATH '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x';

CREATE DATABASE grammar_positional LOCATION '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x' READ ONLY;

CREATE DATABASE grammar_endpoint LOCATION 'grammar_ns' ENDPOINT 'http://127.0.0.1:9';

CREATE DATABASE grammar_options LOCATION '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x' WITH (BOGUS = 1);

CREATE DATABASE;

-- The table lifecycle spells restore as RESTORE, never as a CREATE variant, and the drop has no
-- one-step purge clause.
CREATE TABLE grammar_t (id BIGINT);

CREATE TABLE grammar_t FROM TOMBSTONE;

DROP TABLE grammar_t PURGE;

-- PURGE names an object and has no location form.
PURGE LOCATION '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar';

-- Maintenance spells compaction as OPTIMIZE and index maintenance through CREATE INDEX modes;
-- VACUUM FULL, REINDEX and the standalone OPTIMIZE INDEX statement are gone, and statements
-- missing a required name or target are parser errors.
REINDEX INDEX grammar_idx ON grammar_t;

OPTIMIZE TABLE;

CREATE INDEX;

VACUUM TABLE;

CREATE INDEX grammar_idx;

-- An index lives on a registry-backed table; a dataset path is not an index target, and DROP INDEX
-- names the index only.
CREATE INDEX grammar_path_idx ON '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x.lance' USING BTREE (id);

SHOW INDEXES FROM '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x.lance';

DROP INDEX grammar_path_idx ON '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x.lance';

SHOW INDEXES ON grammar_t;

-- DROP SCHEMA always tombstones the whole subtree; it has no CASCADE branch to opt into.
CREATE SCHEMA grammar_s;

DROP SCHEMA grammar_s CASCADE;

\set VERBOSITY default

-- VACUUM FULL names the statement that replaced it.
VACUUM FULL;

VACUUM FULL '/tmp/hyleon-pg-regress/scratch/lifecycle_grammar/x.lance';

-- The plain spellings are the only ones, and they tombstone the objects they name.
DROP TABLE grammar_t;

PURGE TABLE grammar_t;

DROP SCHEMA grammar_s;

SELECT count(*) FROM information_schema.schemata
WHERE schema_name = 'grammar_s';

PURGE SCHEMA grammar_s;

-- A bare CREATE DATABASE without a location is refused when the deployment configures no default.
SET hyleon_default_storage_location = NULL;
\set VERBOSITY sqlstate
CREATE DATABASE grammar_no_location;
\set VERBOSITY default
