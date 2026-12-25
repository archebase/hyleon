-- INSERT INTO appends to Lance datasets

PRAGMA threads=4;

COPY (
  SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
) TO '/tmp/hyleon-pg-regress/scratch/dml_insert/tmp/lance_insert_append.lance' (FORMAT lance, mode 'overwrite');

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_insert/tmp' AS ns_dml_insert (TYPE LANCE);

SELECT count(*) FROM ns_dml_insert.public.lance_insert_append;

INSERT INTO ns_dml_insert.public.lance_insert_append VALUES (3::BIGINT, 'c'::VARCHAR);

SELECT count(*) FROM ns_dml_insert.public.lance_insert_append;

SELECT sum(id) FROM ns_dml_insert.public.lance_insert_append;

BEGIN TRANSACTION;

INSERT INTO ns_dml_insert.public.lance_insert_append SELECT 4::BIGINT AS id, 'd'::VARCHAR AS s;

ROLLBACK;

SELECT count(*) FROM ns_dml_insert.public.lance_insert_append;

BEGIN TRANSACTION;

INSERT INTO ns_dml_insert.public.lance_insert_append SELECT 4::BIGINT AS id, 'd'::VARCHAR AS s;

COMMIT;

SELECT count(*) FROM ns_dml_insert.public.lance_insert_append;

SELECT sum(id) FROM ns_dml_insert.public.lance_insert_append;

DETACH ns_dml_insert;
