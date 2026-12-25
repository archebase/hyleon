-- The settings a client reads and writes. The session answers these itself rather than forwarding
-- them to the engine, so the name, the spelling, the reset and the value a client reads back have
-- to stay PostgreSQL's.
SHOW TimeZone;
SET TimeZone = 'UTC';
SHOW TimeZone;
RESET TimeZone;
SHOW DateStyle;
SHOW IntervalStyle;
SHOW standard_conforming_strings;
SHOW integer_datetimes;
SHOW server_encoding;
-- jit is a setting the session does not own, so the engine answers it; the value a client reads back
-- and the command tag it gets are PostgreSQL's.
SET jit = off;
SHOW jit;
-- application_name is the identity the client sent in its startup packet, so a set is visible to
-- the client that set it. What a reset leaves behind is that client's own value (psql, or
-- pg_regress/<test>), which is why the reset is executed here and not asserted.
SET application_name = 'hyleon.corpus';
SHOW application_name;
RESET application_name;
-- The metadata store is opened once per process, from the deployment's TOML, and shared by every
-- session. A session that sets one of its parameters either decides the registry for every other
-- session or changes nothing, and both are refused while the statement runs (55P02) instead of
-- being stored and echoed. Merged from src/physical_ai/lance/test/sql/metadata_store_scope.test:
-- the spec asserted that a second SET is refused because the store is already open; here the store
-- is the deployment's from the first statement, so every SET is the second one. That includes the
-- value the deployment opened with, which no longer has a "not a change" path, and RESET, which
-- must not depend on the store having been opened yet.
\set VERBOSITY sqlstate
SET hyleon_metadata_path = '/tmp/hyleon-pg-regress/scratch/session/other.duckdb';
SET hyleon_metadata_path = '/tmp/hyleon-pg-regress/metadata.duckdb';
SET GLOBAL hyleon_metadata_path = '/tmp/hyleon-pg-regress/scratch/session/other.duckdb';
SET hyleon_metadata_backend = 'postgres';
SET hyleon_metadata_dsn = 'host=elsewhere';
RESET hyleon_metadata_path;
\set VERBOSITY default
-- None of the refused statements changed the configuration: the store in use is still the one the
-- deployment opened, no store file appeared at the path that was asked for, and the catalogs
-- registered in it are still reachable.
SHOW hyleon_metadata_path;
SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/session/*.duckdb');
SELECT database_name FROM duckdb_databases() WHERE database_name IN ('hyleon', 'hyleon_ro') ORDER BY 1;

-- The grammar the catalog statements are parsed by is the server's own opt-in: every session is put
-- on it before the first statement arrives, and a client that cleared it would lose CREATE DATABASE,
-- CREATE TABLE ... LOCATION, ALTER TABLE ... SET SCHEMA and the rest, so changing it is refused like the store.
\set VERBOSITY sqlstate
SET active_grammar_extensions = [];
SET active_grammar_extensions = ['physical_ai'];
RESET active_grammar_extensions;
\set VERBOSITY default
