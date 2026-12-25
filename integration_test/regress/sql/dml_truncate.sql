-- TRUNCATE TABLE is a logical delete; OPTIMIZE rewrites the live rows and VACUUM reclaims what the
-- truncate left behind. Merged from src/Physical_ai/lance/test/sql/dml_truncate.test.
--
-- The engine parses TRUNCATE TABLE as a DELETE with no filter, so a truncate is a write to the
-- dataset and not a rewrite of it: rows are deleted in the Lance sense, the files that held them
-- stay where they are, and the space they take comes back through OPTIMIZE and VACUUM.
--
-- A maintenance statement answers with a metrics JSON whose byte counters move by a few bytes
-- between runs, so each answer is captured and asserted by operation, target and non-negative
-- counters instead of the whole JSON.

CREATE DATABASE trunc_tr LOCATION '/tmp/hyleon-pg-regress/scratch/dml_truncate/truncate';

CREATE TABLE trunc_tr.public.truncate_table AS
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s;

SELECT count(*) FROM trunc_tr.public.truncate_table;

SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/dml_truncate/truncate/truncate_table.lance/data/**');

TRUNCATE TABLE trunc_tr.public.truncate_table;

SELECT count(*) FROM trunc_tr.public.truncate_table;

-- The data files are still there: what a truncate deletes is rows, and the versions that still
-- reference those files are what keeps them on disk.
SELECT sign(count(*)) FROM glob('/tmp/hyleon-pg-regress/scratch/dml_truncate/truncate/truncate_table.lance/data/**');

\o /tmp/hyleon-pg-regress/scratch/dml_truncate/optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE trunc_tr.public.truncate_table;
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/truncate_table.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.files_removed') AS BIGINT) >= 0 AS files_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/dml_truncate/optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/dml_truncate/vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM TABLE trunc_tr.public.truncate_table WITH (older_than_seconds = 0);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/truncate_table.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.old_versions') AS BIGINT) AS old_versions
FROM read_text('/tmp/hyleon-pg-regress/scratch/dml_truncate/vacuum.txt');

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/dml_truncate/truncate/truncate_table.lance/data/**');

-- The table is still there and usable after the files are gone.
INSERT INTO trunc_tr.public.truncate_table VALUES (3::BIGINT, 'c'::VARCHAR);

SELECT sum(id) FROM trunc_tr.public.truncate_table;

DROP DATABASE trunc_tr;

PURGE DATABASE trunc_tr;

-- The same statement through a Lance namespace.
ATTACH '/tmp/hyleon-pg-regress/scratch/dml_truncate/tmp' AS ns_tr (TYPE LANCE);

CREATE OR REPLACE TABLE ns_tr.public.truncate_table_test AS
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s;

SELECT count(*) FROM ns_tr.public.truncate_table_test;

TRUNCATE TABLE ns_tr.public.truncate_table_test;

SELECT count(*) FROM ns_tr.public.truncate_table_test;

\o /tmp/hyleon-pg-regress/scratch/dml_truncate/ns_optimize.txt
\pset format unaligned
\pset tuples_only on
OPTIMIZE TABLE ns_tr.public.truncate_table_test;
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/truncate_table_test.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.fragment_compaction.fragments_removed') AS BIGINT) >= 0 AS fragments_nonnegative
FROM read_text('/tmp/hyleon-pg-regress/scratch/dml_truncate/ns_optimize.txt');

\o /tmp/hyleon-pg-regress/scratch/dml_truncate/ns_vacuum.txt
\pset format unaligned
\pset tuples_only on
VACUUM TABLE ns_tr.public.truncate_table_test WITH (older_than_seconds = 0);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS operation,
       split_part(rtrim(content), '|', 2) LIKE '%/truncate_table_test.lance' AS target_is_the_dataset,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.bytes_removed') AS BIGINT) >= 0 AS bytes_nonnegative,
       CAST(json_extract(split_part(rtrim(content), '|', 3), '$.old_versions') AS BIGINT) AS old_versions
FROM read_text('/tmp/hyleon-pg-regress/scratch/dml_truncate/ns_vacuum.txt');

INSERT INTO ns_tr.public.truncate_table_test VALUES (3::BIGINT, 'c'::VARCHAR);

SELECT sum(id) FROM ns_tr.public.truncate_table_test;

DETACH ns_tr;
