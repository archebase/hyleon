-- DROP TABLE deletes Lance datasets in attached directory namespaces

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_drop_table/tmp/nsroot/drop_table_basic.lance' (FORMAT lance, mode 'overwrite');

COPY (
  SELECT 1::BIGINT AS id
) TO '/tmp/hyleon-pg-regress/scratch/dml_drop_table/tmp/unsafe.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_drop_table/tmp/nsroot' AS ns_dml_drop_table (TYPE LANCE);

SELECT count(*) FROM ns_dml_drop_table.public.drop_table_basic;

DROP TABLE ns_dml_drop_table.public.drop_table_basic;

-- The dataset is gone, and the scanner says so. The message carries the crate source file it
-- failed in, which is a build machine path, so only the SQLSTATE can be pinned.
\set VERBOSITY sqlstate
SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_drop_table/tmp/nsroot/drop_table_basic.lance';
\set VERBOSITY default

DROP TABLE IF EXISTS ns_dml_drop_table.public.drop_table_basic;

-- A path-like name never resolves to a namespace table, so the DROP fails while
-- binding and can never reach a dataset outside the namespace root.
DROP TABLE ns_dml_drop_table.public."../unsafe";

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/dml_drop_table/tmp/unsafe.lance';

DETACH ns_dml_drop_table;
