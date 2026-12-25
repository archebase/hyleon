-- MemWAL DML: default enabled tables, PK/no-PK paths, transactions and MERGE

PRAGMA threads=2;

CREATE DATABASE mw_dml LOCATION '/tmp/hyleon-pg-regress/scratch/mem_wal_dml/mw_dml';

CREATE TABLE mw_dml.public.pk_t (id BIGINT PRIMARY KEY, v BIGINT, tag VARCHAR);

INSERT INTO mw_dml.public.pk_t VALUES (1, 10, 'a'), (2, 20, 'b'), (3, 30, 'c');
INSERT INTO mw_dml.public.pk_t VALUES (2, 200, 'b2'), (4, 40, 'd');

SELECT id, v, tag FROM mw_dml.public.pk_t ORDER BY id;
SELECT count(*) AS row_count, sum(v) AS total_v FROM mw_dml.public.pk_t;

UPDATE mw_dml.public.pk_t SET v = v + 1, tag = upper(tag) WHERE id = 2;
DELETE FROM mw_dml.public.pk_t WHERE id = 3;
SELECT id, v, tag FROM mw_dml.public.pk_t ORDER BY id;

UPDATE mw_dml.public.pk_t SET id = id + 10 WHERE id = 1;
SELECT id, v, tag FROM mw_dml.public.pk_t ORDER BY id;

MERGE INTO mw_dml.public.pk_t AS t
USING (SELECT 12::BIGINT AS id, 202::BIGINT AS v, 'x'::VARCHAR AS tag
       UNION ALL SELECT 5::BIGINT, 50::BIGINT, 'e'::VARCHAR) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET v = src.v, tag = src.tag
WHEN NOT MATCHED THEN INSERT (id, v, tag) VALUES (src.id, src.v, src.tag);
SELECT id, v, tag FROM mw_dml.public.pk_t ORDER BY id;

BEGIN TRANSACTION;
INSERT INTO mw_dml.public.pk_t VALUES (99, 99, 'rollback');
ROLLBACK;
SELECT count(*) FROM mw_dml.public.pk_t WHERE id = 99;

BEGIN TRANSACTION;
UPDATE mw_dml.public.pk_t SET v = 777 WHERE id = 12;
COMMIT;
SELECT v FROM mw_dml.public.pk_t WHERE id = 12;

CREATE TABLE mw_dml.public.nopk_t (id BIGINT, v BIGINT);
INSERT INTO mw_dml.public.nopk_t VALUES (1, 10), (2, 20);
INSERT INTO mw_dml.public.nopk_t VALUES (3, 30);
SELECT id, v FROM mw_dml.public.nopk_t ORDER BY id;
UPDATE mw_dml.public.nopk_t SET v = v * 2 WHERE id = 2;
DELETE FROM mw_dml.public.nopk_t WHERE id = 1;
SELECT id, v FROM mw_dml.public.nopk_t ORDER BY id;

CREATE TABLE mw_dml.public.complex_t (
  id BIGINT PRIMARY KEY,
  label VARCHAR,
  tags VARCHAR[],
  scores FLOAT[4],
  meta STRUCT(name VARCHAR, n BIGINT)
);
INSERT INTO mw_dml.public.complex_t VALUES
  (1, 'old', ['a', 'b'], [1, 0, 0, 0], {'name': 'x', 'n': 7}),
  (2, 'old', ['c'], [0, 1, 0, 0], {'name': 'y', 'n': 8});
SELECT id, label, tags, scores, meta FROM mw_dml.public.complex_t ORDER BY id;
UPDATE mw_dml.public.complex_t SET label = 'new' WHERE id = 1;
SELECT id, label, tags, scores, meta FROM mw_dml.public.complex_t ORDER BY id;
UPDATE mw_dml.public.complex_t SET tags = ['d', 'e'], scores = [1, 0, 0, 0]::FLOAT[4], meta = {'name': 'z', 'n': 9} WHERE id = 1;
SELECT id, label, tags, scores, meta FROM mw_dml.public.complex_t ORDER BY id;
UPDATE mw_dml.public.complex_t SET tags = []::VARCHAR[] WHERE id = 1;
SELECT id, label, tags, scores, meta FROM mw_dml.public.complex_t ORDER BY id;
OPTIMIZE TABLE mw_dml.public.complex_t;
SELECT id, label, tags, scores, meta FROM mw_dml.public.complex_t ORDER BY id;
DELETE FROM mw_dml.public.complex_t WHERE id = 2;
SELECT id, label, tags, scores, meta FROM mw_dml.public.complex_t ORDER BY id;

CREATE TABLE mw_dml.public.composite_t (
  a BIGINT,
  b VARCHAR,
  v BIGINT,
  PRIMARY KEY (a, b)
);
INSERT INTO mw_dml.public.composite_t VALUES (1, 'x', 10), (1, 'y', 20), (2, 'x', 30);
SELECT a, b, v FROM mw_dml.public.composite_t ORDER BY a, b;
UPDATE mw_dml.public.composite_t SET v = v + 1 WHERE a = 1 AND b = 'x';
DELETE FROM mw_dml.public.composite_t WHERE a = 2 AND b = 'x';
SELECT a, b, v FROM mw_dml.public.composite_t ORDER BY a, b;
OPTIMIZE TABLE mw_dml.public.composite_t;
SELECT a, b, v FROM mw_dml.public.composite_t ORDER BY a, b;

CREATE TABLE mw_dml.public.complex_ctas AS
  SELECT 1::BIGINT AS id, ['x', 'y']::VARCHAR[] AS tags,
         {'n': 5} AS meta;
SELECT id, tags, meta FROM mw_dml.public.complex_ctas ORDER BY id;

DROP DATABASE mw_dml;
PURGE DATABASE mw_dml;
