-- DELETE FROM ... WHERE ... deletes rows in Lance datasets

PRAGMA threads=4;

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s
  UNION ALL
  SELECT 4::BIGINT AS id, 'd'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_basic.lance' (FORMAT lance, mode 'overwrite');

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s
  UNION ALL
  SELECT 4::BIGINT AS id, 'd'::VARCHAR AS s
  UNION ALL
  SELECT 5::BIGINT AS id, 'e'::VARCHAR AS s
  UNION ALL
  SELECT 6::BIGINT AS id, 'f'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_predicate.lance' (FORMAT lance, mode 'overwrite');

CREATE OR REPLACE TEMP TABLE v_basic AS
  SELECT count(*)::BIGINT AS c
  FROM glob('/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_basic.lance/_versions/*');

CREATE OR REPLACE TEMP TABLE v_pred AS
  SELECT count(*)::BIGINT AS c
  FROM glob('/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_predicate.lance/_versions/*');

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_delete/tmp' AS del_ns_dml_delete (TYPE LANCE);

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_basic;

DELETE FROM del_ns_dml_delete.public.lance_delete_basic WHERE id <= 2;

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_basic;

SELECT sum(id) FROM del_ns_dml_delete.public.lance_delete_basic;

SELECT ((SELECT c FROM v_basic) + 1) = (SELECT count(*)::BIGINT FROM glob('/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_basic.lance/_versions/*'));

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_predicate;

DELETE FROM del_ns_dml_delete.public.lance_delete_predicate WHERE id BETWEEN 2 AND 4 OR s IN ('f');

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_predicate;

SELECT sum(id) FROM del_ns_dml_delete.public.lance_delete_predicate;

SELECT ((SELECT c FROM v_pred) + 1) = (SELECT count(*)::BIGINT FROM glob('/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_predicate.lance/_versions/*'));

BEGIN TRANSACTION;

DELETE FROM del_ns_dml_delete.public.lance_delete_basic WHERE id = 3;

ROLLBACK;

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_basic;

BEGIN TRANSACTION;

DELETE FROM del_ns_dml_delete.public.lance_delete_predicate WHERE id = 1;

COMMIT;

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_predicate;

DELETE FROM del_ns_dml_delete.public.lance_delete_basic;

SELECT count(*) FROM del_ns_dml_delete.public.lance_delete_basic;

SELECT ((SELECT c FROM v_basic) + 2) = (SELECT count(*)::BIGINT FROM glob('/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_basic.lance/_versions/*'));

DETACH del_ns_dml_delete;

-- DELETE with a subquery, and with a USING relation, resolves the matched rows and deletes them by row id

COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s UNION ALL SELECT 1::BIGINT AS id, 'b'::VARCHAR AS s UNION ALL SELECT 2::BIGINT AS id, 'c'::VARCHAR AS s UNION ALL SELECT 2::BIGINT AS id, 'd'::VARCHAR AS s UNION ALL SELECT 3::BIGINT AS id, 'e'::VARCHAR AS s) TO '/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_subquery.lance' (FORMAT lance, mode 'overwrite');

COPY (SELECT 2::BIGINT AS id UNION ALL SELECT 3::BIGINT AS id) TO '/tmp/hyleon-pg-regress/scratch/dml_delete/tmp/lance_delete_using.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_delete/tmp' AS del_ns_dml_delete_rows (TYPE LANCE);

SELECT count(*) FROM del_ns_dml_delete_rows.public.lance_delete_subquery;

DELETE FROM del_ns_dml_delete_rows.public.lance_delete_subquery WHERE id IN (SELECT id FROM del_ns_dml_delete_rows.public.lance_delete_subquery GROUP BY id HAVING count(*) > 1);

SELECT count(*) FROM del_ns_dml_delete_rows.public.lance_delete_subquery;

SELECT sum(id) FROM del_ns_dml_delete_rows.public.lance_delete_subquery;

DELETE FROM del_ns_dml_delete_rows.public.lance_delete_subquery t USING del_ns_dml_delete_rows.public.lance_delete_using s WHERE t.id = s.id;

SELECT count(*) FROM del_ns_dml_delete_rows.public.lance_delete_subquery;

DETACH del_ns_dml_delete_rows;
