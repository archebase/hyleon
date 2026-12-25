-- COPY TO (FORMAT lance) writes datasets

PRAGMA threads=4;

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_basic.lance' (FORMAT lance, mode 'overwrite');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_basic.lance';

SELECT sum(id) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_basic.lance';

COPY (
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_basic.lance' (FORMAT lance, mode 'append');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_basic.lance';

SELECT sum(id) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_basic.lance';

COPY (
  SELECT 1::BIGINT AS id, 'x'::VARCHAR AS s
  LIMIT 0
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_empty.lance' (FORMAT lance, mode 'overwrite', write_empty_file true);

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_empty.lance';

COPY (
  SELECT i::BIGINT AS id, 'x'::VARCHAR AS s
  FROM range(0, 10000) tbl(i)
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_parallel.lance' (FORMAT lance, mode 'overwrite');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_parallel.lance';

COPY (
  SELECT 1::BIGINT AS id, 'v'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_20.lance' (FORMAT lance, mode 'overwrite', data_storage_version '2.0');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_20.lance';

COPY (
  SELECT 1::BIGINT AS id, 'v'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_21.lance' (FORMAT lance, mode 'overwrite', data_storage_version '2.1');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_21.lance';

COPY (
  SELECT 1::BIGINT AS id, 'v'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_22.lance' (FORMAT lance, mode 'overwrite', data_storage_version '2.2');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_22.lance';

COPY (
  SELECT 1::BIGINT AS id, 'v'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_stable.lance' (FORMAT lance, mode 'overwrite', data_storage_version 'stable');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_stable.lance';

COPY (
  SELECT 1::BIGINT AS id, 'v'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_next.lance' (FORMAT lance, mode 'overwrite', data_storage_version 'next');

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_with_version_next.lance';

-- The writer names the crate source file it failed in, which is a build machine path, so the
-- message text cannot be pinned; the SQLSTATE is what a client can depend on.
\set VERBOSITY sqlstate
COPY (
  SELECT 1::BIGINT AS id, 'x'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_copy_to/tmp/lance_write_bad_version.lance' (FORMAT lance, mode 'overwrite', data_storage_version 'bad_version');
\set VERBOSITY default
