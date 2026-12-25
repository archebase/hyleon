-- Lance custom SQL is provided by the opt-in grammar extension
SELECT extension_name, loaded
FROM duckdb_extensions()
WHERE extension_name = 'physical_ai';

SELECT name
FROM duckdb_grammar_extensions()
WHERE name = 'physical_ai';

-- Maintenance compaction is OPTIMIZE now; the grammar extension claims it for the Lance statements.
-- The answer carries a metrics JSON; only operation, target and non-negative counters are asserted.
\o /tmp/hyleon-pg-regress/scratch/grammar_extension/optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE '/tmp/hyleon-pg-regress/lance/test/data/bigann_tiny/base.lance';
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/bigann_tiny/base.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/grammar_extension/optimize.txt');

SELECT current_setting('active_grammar_extensions')::VARCHAR;

-- A bare statement works on every live table of the current default database.
CREATE DATABASE ext_db LOCATION '/tmp/hyleon-pg-regress/scratch/grammar_extension/ext_db';

CREATE TABLE ext_db.public.t AS SELECT 1::BIGINT AS id;

USE ext_db;

\o /tmp/hyleon-pg-regress/scratch/grammar_extension/bare_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE;
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/ext_db/t.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/grammar_extension/bare_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/grammar_extension/bare_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM;
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/ext_db/t.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.mem_wal_generations_removed') AS BIGINT) >= 0 AS generations_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/grammar_extension/bare_vacuum.txt');

USE hyleon;

-- The keywords that still need a target keep their parse errors.
\set VERBOSITY sqlstate
OPTIMIZE TABLE;
CREATE INDEX;
VACUUM TABLE;
\set VERBOSITY default

-- An index is an Hyleon catalog object of a registry-backed table: a plain engine table has no
-- registry row to hold one, so CREATE INDEX is refused instead of building an index no catalog
-- surface could find.
CREATE TEMP TABLE native_index_table (id INTEGER);

INSERT INTO native_index_table VALUES (1), (2);

\set VERBOSITY sqlstate
CREATE INDEX native_index ON native_index_table (id);
\set VERBOSITY default

TRUNCATE TABLE native_index_table;

DROP TABLE native_index_table;

DROP DATABASE ext_db;

PURGE DATABASE ext_db;
