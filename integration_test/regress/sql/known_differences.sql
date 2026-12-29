-- Known differences and resolved compatibility probes. The expectation next to this file
-- records the current server behavior. Resolved probes remain here to prevent regressions;
-- the other listed differences are unchanged.
--
--   1. a statement that writes answers with a result set ("Count 1") instead of a command tag
--   2. resolved: current_setting() and set_config() see the settings the session owns
--   3. resolved: an unconstrained numeric preserves the parsed DECIMAL scale (3.25 stays 3.25)
--   4. octet_length() resolves a literal through the engine's overloads, not PostgreSQL's
--   5. integer division by zero yields Infinity instead of division_by_zero
--   6. SAVEPOINT and ROLLBACK TO SAVEPOINT are parser errors
--   7. DDL inside an explicit transaction is refused
--   8. an error that is otherwise right keeps the engine's `Catalog Error: ` prefix
--   9. regexp_extract with a group index and a pattern without groups answers an empty string
--      instead of the whole match or an error
CREATE TABLE divergence_rows (id INTEGER);
SET application_name = 'known_differences';
SELECT current_setting('application_name') AS current_name;
SELECT set_config('application_name', 'known_differences_set', false) AS set_name;
SELECT current_setting('application_name') AS current_name_after_set;
RESET application_name;
INSERT INTO divergence_rows VALUES (1);
SELECT octet_length('héllo') AS bytes;
SELECT 3.25::numeric AS numeric_value;
CREATE TABLE divergence_probe.dup (id INTEGER);
CREATE TABLE divergence_probe.dup (id INTEGER);
SELECT 1 / 0 AS division;
DROP SCHEMA divergence_missing_schema;
SAVEPOINT divergence_savepoint;
CREATE TABLE main_probe (id INTEGER);
SELECT count(*) AS main_schema_columns
FROM information_schema.columns
WHERE table_schema = 'main' AND table_name = 'main_probe';
BEGIN;
CREATE TABLE divergence_probe.in_tx (id INTEGER);
ROLLBACK;
DROP TABLE main_probe;
DROP TABLE divergence_probe.nn;
DROP TABLE divergence_probe.dup;
DROP TABLE divergence_probe.t;
DROP SCHEMA divergence_probe;
DROP TABLE divergence_rows;

-- 9. regexp_extract(..., group=1) with a pattern that has no groups answers '' instead of the match.
SELECT regexp_extract('CMD-000178', '[A-Z]{3}-[0-9]{6}', 1) AS missing_group;
