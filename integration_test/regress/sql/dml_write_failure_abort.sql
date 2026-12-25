-- A failed COPY/CTAS must not commit the batches that reached the writer, and must not leave a dataset directory behind
--
-- Reading back the dataset the aborted COPY was meant to create reports the Lance crate's source
-- location and the registry path of the machine that built it, so that one statement is pinned by
-- SQLSTATE (`\set VERBOSITY sqlstate`); every other message is compared as it is.

-- The error is raised after the writer has received many batches.
COPY (
  SELECT i, CASE WHEN i = 100000 THEN error('boom') ELSE i END AS v
  FROM range(0, 200000) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/tmp/write_failure_copy.lance' (FORMAT lance, mode 'create');

\set VERBOSITY sqlstate
SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/tmp/write_failure_copy.lance';
\set VERBOSITY default

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/tmp' AS write_failure_ns_dml_write_failure_abort (TYPE LANCE);

CREATE OR REPLACE TABLE write_failure_ns_dml_write_failure_abort.public.write_failure_ctas AS
  SELECT i, CASE WHEN i = 100000 THEN error('boom') ELSE i END AS v
  FROM range(0, 200000) t(i);

-- The aborted CTAS must not leave a catalog table behind.
SELECT count(*) FROM information_schema.tables WHERE table_name = 'write_failure_ctas';

SELECT count(*) FROM write_failure_ns_dml_write_failure_abort.public.write_failure_ctas;

DETACH write_failure_ns_dml_write_failure_abort;

-- A failed write must not leave the dataset directory behind either. The Lance writer creates the
-- directories its dataset needs - including the parent directory of the path DuckDB was given, which
-- DuckDB's own copy output lifecycle does not create and therefore does not remove - so the
-- statement has to take back what it created.
COPY (
  SELECT i, CASE WHEN i = 100000 THEN error('boom') ELSE i END AS v
  FROM range(0, 200000) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/missing_parent/failed.lance' (FORMAT lance, mode 'create');

-- No directory below the parent means no dataset: this is the leftover an aborted write used to
-- keep, and the directory namespace reports such a name as a table that cannot be opened.
SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/missing_parent/*/');

-- A write into a dataset that is already there is not free to remove it: the failed statement wrote
-- into somebody's dataset and leaves it as it was.
COPY (SELECT 1::BIGINT AS x) TO '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/keep.lance' (FORMAT lance);

COPY (
  SELECT i, CASE WHEN i = 100000 THEN error('boom') ELSE i END AS v
  FROM range(0, 200000) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/keep.lance' (FORMAT lance, mode 'append');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/keep.lance';

-- The same for a CTAS of an attached catalog: no table and no directory.
ATTACH '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/ns' AS write_failure_leftover_ns_dml_write_failure_abort (TYPE LANCE);

CREATE TABLE write_failure_leftover_ns_dml_write_failure_abort.public.failed_ctas AS
  SELECT i, CASE WHEN i = 100000 THEN error('boom') ELSE i END AS v
  FROM range(0, 200000) t(i);

SELECT count(*) FROM (SHOW TABLES FROM write_failure_leftover_ns_dml_write_failure_abort.public);

SELECT count(*) FROM glob('/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/ns/*/');

-- A write that succeeds still leaves its dataset, so the cleanup above cannot take a committed
-- dataset with it.
COPY (SELECT 7::BIGINT AS x) TO '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/ok.lance' (FORMAT lance);

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_write_failure_abort/write_failure_leftover/ok.lance';

DETACH write_failure_leftover_ns_dml_write_failure_abort;
