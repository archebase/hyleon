-- A dataset this session cannot open keeps its name as a table, and no statement reports it as absent
--
-- The refusal quotes the Lance error it got, and that error ends in the Lance crate's source location
-- and the registry path of the machine that built it, which differs between a local build and the CI
-- image. Those statements are therefore pinned by SQLSTATE (`\set VERBOSITY sqlstate`); what they
-- pin is that the name is refused as taken, not how the open failure is worded. Every other message
-- in this file is compared as it is.

-- Use /tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience so each test run gets a fresh directory.
COPY (SELECT 1::BIGINT AS id, 'hello'::VARCHAR AS msg)
TO '/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/good_table.lance' (FORMAT lance, mode 'overwrite');

-- Create a bad table by writing a valid dataset then corrupting its manifest.
COPY (SELECT 42::BIGINT AS x)
TO '/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/bad_table.lance' (FORMAT lance, mode 'overwrite');

COPY (SELECT 'corrupt'::VARCHAR AS garbage)
TO '/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/bad_table.lance/_versions/1.manifest' (FORMAT csv, header false);

ATTACH '/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable' AS ns_namespace_bad_table_resilience (TYPE LANCE);

-- The name is taken by a dataset, so it is a table in the catalog whether or not this session can
-- read it. A name that disappears from the catalog without a statement saying so is a name no
-- statement can act on, and the dataset below it may be one only an operator can recover.
SELECT count(*) FROM (SHOW TABLES FROM ns_namespace_bad_table_resilience.public) WHERE name = 'bad_table';

-- Querying the good table must still work.
SELECT * FROM ns_namespace_bad_table_resilience.public.good_table;

-- Every statement that reads the bad table reports why, instead of reporting the name as absent.
\set VERBOSITY sqlstate
SELECT * FROM ns_namespace_bad_table_resilience.public.bad_table;

SELECT count(*) FROM ns_namespace_bad_table_resilience.public.bad_table;
\set VERBOSITY default

-- A write reports an error as well. Which one comes from DuckDB's insert binder, because the columns
-- of a dataset that cannot be opened are unknown: the entry carries none, and the column count is
-- the first thing an insert checks. The statement fails either way - it does not write.
INSERT INTO ns_namespace_bad_table_resilience.public.bad_table VALUES (1);

-- A statement that only wanted the name is refused, because the data below the name may be a
-- dataset this session cannot read: an open failure says nothing about what is there.
\set VERBOSITY sqlstate
CREATE TABLE ns_namespace_bad_table_resilience.public.bad_table (x BIGINT);

CREATE TABLE IF NOT EXISTS ns_namespace_bad_table_resilience.public.bad_table (x BIGINT);
\set VERBOSITY default

-- Nothing below the name was removed by the refused statements.
SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/bad_table.lance/**');

-- DROP TABLE asks for the name, so it removes the dataset below it: without this statement there
-- would be no way to get rid of a dataset that cannot be read without creating a new table.
DROP TABLE ns_namespace_bad_table_resilience.public.bad_table;

SELECT count(*) FROM (SHOW TABLES FROM ns_namespace_bad_table_resilience.public) WHERE name = 'bad_table';

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/bad_table.lance/**');

-- CREATE OR REPLACE TABLE is the other statement that may clear the name: it replaces the dataset
-- with the table the statement describes.
COPY (SELECT 43::BIGINT AS x)
TO '/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/bad_table.lance' (FORMAT lance, mode 'overwrite');

COPY (SELECT 'corrupt'::VARCHAR AS garbage)
TO '/tmp/hyleon-pg-regress/scratch/namespace_bad_table_resilience/nsroot_badtable/bad_table.lance/_versions/1.manifest' (FORMAT csv, header false);

CREATE OR REPLACE TABLE ns_namespace_bad_table_resilience.public.bad_table (x BIGINT);

INSERT INTO ns_namespace_bad_table_resilience.public.bad_table VALUES (7);

SELECT x FROM ns_namespace_bad_table_resilience.public.bad_table;

DROP TABLE ns_namespace_bad_table_resilience.public.bad_table;

DETACH ns_namespace_bad_table_resilience;
