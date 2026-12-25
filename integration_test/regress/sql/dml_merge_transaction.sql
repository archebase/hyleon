-- MERGE INTO commit/rollback behavior on Lance tables

PRAGMA threads=4;

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_merge_transaction/tmp/lance_merge_txn.lance' (FORMAT lance, mode 'overwrite');

CREATE OR REPLACE TEMP TABLE merge_txn_versions AS
  SELECT count(*)::BIGINT AS c
  FROM glob('/tmp/hyleon-pg-regress/scratch/dml_merge_transaction/tmp/lance_merge_txn.lance/_versions/*');

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_merge_transaction/tmp' AS merge_txn_ns_dml_merge_transaction (TYPE LANCE);

BEGIN TRANSACTION;

MERGE INTO merge_txn_ns_dml_merge_transaction.public.lance_merge_txn AS t
USING (
  SELECT 2::BIGINT AS id, 'bb'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s
) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET s = src.s
WHEN NOT MATCHED THEN INSERT (id, s) VALUES (src.id, src.s);

ROLLBACK;

SELECT id, s FROM merge_txn_ns_dml_merge_transaction.public.lance_merge_txn ORDER BY id;

SELECT (SELECT c FROM merge_txn_versions) =
       (SELECT count(*)::BIGINT FROM glob('/tmp/hyleon-pg-regress/scratch/dml_merge_transaction/tmp/lance_merge_txn.lance/_versions/*'));

BEGIN TRANSACTION;

MERGE INTO merge_txn_ns_dml_merge_transaction.public.lance_merge_txn AS t
USING (
  SELECT 2::BIGINT AS id, 'bb'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s
) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET s = src.s
WHEN NOT MATCHED THEN INSERT (id, s) VALUES (src.id, src.s);

COMMIT;

SELECT id, s FROM merge_txn_ns_dml_merge_transaction.public.lance_merge_txn ORDER BY id;

SELECT ((SELECT c FROM merge_txn_versions) + 1) =
       (SELECT count(*)::BIGINT FROM glob('/tmp/hyleon-pg-regress/scratch/dml_merge_transaction/tmp/lance_merge_txn.lance/_versions/*'));

BEGIN TRANSACTION;

MERGE INTO merge_txn_ns_dml_merge_transaction.public.lance_merge_txn AS t
USING (SELECT 999::BIGINT AS id, 'noop'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN NOT MATCHED THEN DO NOTHING;

COMMIT;

SELECT ((SELECT c FROM merge_txn_versions) + 1) =
       (SELECT count(*)::BIGINT FROM glob('/tmp/hyleon-pg-regress/scratch/dml_merge_transaction/tmp/lance_merge_txn.lance/_versions/*'));

DETACH merge_txn_ns_dml_merge_transaction;
