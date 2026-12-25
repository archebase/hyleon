-- UPDATE ... SET ... WHERE updates Lance datasets

PRAGMA threads=4;

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, NULL::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_update/tmp/lance_update_basic.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_update/tmp' AS ns_dml_update (TYPE LANCE);

SELECT id, s IS NULL FROM ns_dml_update.public.lance_update_basic ORDER BY id;

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_basic SET s = 'bb' WHERE id = 2;

COMMIT;

SELECT s FROM ns_dml_update.public.lance_update_basic WHERE id = 2;

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_basic SET s = 'x' WHERE TRUE;

ROLLBACK;

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_basic SET id = id + 10 WHERE id = 1;

ROLLBACK;

SELECT id FROM ns_dml_update.public.lance_update_basic WHERE s = 'a';

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_basic SET s = NULL WHERE id = 1;

COMMIT;

SELECT s IS NULL FROM ns_dml_update.public.lance_update_basic WHERE id = 1;

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_basic
SET id = id + 100, s = 'c'
WHERE s IS NULL;

COMMIT;

SELECT id, s FROM ns_dml_update.public.lance_update_basic ORDER BY id;

UPDATE ns_dml_update.public.lance_update_basic SET s = 'z' WHERE id = 999;

SELECT s FROM ns_dml_update.public.lance_update_basic WHERE id = 2;

UPDATE ns_dml_update.public.lance_update_basic SET s = 'x';

SELECT COUNT(*) FROM ns_dml_update.public.lance_update_basic WHERE s = 'x';

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_basic SET s = DEFAULT WHERE id = 2;

COMMIT;

SELECT s IS NULL FROM ns_dml_update.public.lance_update_basic WHERE id = 2;

CREATE OR REPLACE TABLE ns_dml_update.public.lance_update_default (id BIGINT, v INTEGER DEFAULT 42);

BEGIN TRANSACTION;

INSERT INTO ns_dml_update.public.lance_update_default VALUES (1, 0);

COMMIT;

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_default SET v = DEFAULT WHERE id = 1;

COMMIT;

SELECT v FROM ns_dml_update.public.lance_update_default WHERE id = 1;

COPY (
  SELECT 1::BIGINT AS id, 'ABA'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'AxA'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, NULL::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_update/tmp/lance_update_exprs.lance' (FORMAT lance, mode 'overwrite');

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_exprs
SET s = replace(s, 'A', 'X')
WHERE s IS NOT NULL;

COMMIT;

SELECT id, s FROM ns_dml_update.public.lance_update_exprs ORDER BY id;

BEGIN TRANSACTION;

UPDATE ns_dml_update.public.lance_update_exprs
SET s = CASE WHEN id = 2 THEN lower(s) ELSE s END
WHERE s IS NOT NULL;

COMMIT;

SELECT id, s FROM ns_dml_update.public.lance_update_exprs ORDER BY id;

DETACH ns_dml_update;
