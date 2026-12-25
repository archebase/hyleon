-- MERGE INTO supports matched/not-matched actions on Lance tables

PRAGMA threads=4;

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_merge/tmp' AS merge_ns_dml_merge (TYPE LANCE);

CREATE OR REPLACE TABLE merge_ns_dml_merge.public.lance_merge_upsert AS
SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
UNION ALL
SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s;

MERGE INTO merge_ns_dml_merge.public.lance_merge_upsert AS t
USING (
  SELECT 2::BIGINT AS id, 'bb'::VARCHAR AS s
  UNION ALL
  SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s
) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET s = src.s
WHEN NOT MATCHED THEN INSERT (id, s) VALUES (src.id, src.s);

SELECT id, s FROM merge_ns_dml_merge.public.lance_merge_upsert ORDER BY id;

MERGE INTO merge_ns_dml_merge.public.lance_merge_upsert AS t
USING (SELECT 1::BIGINT AS id) AS src
ON t.id = src.id
WHEN MATCHED THEN DELETE;

SELECT id, s FROM merge_ns_dml_merge.public.lance_merge_upsert ORDER BY id;

MERGE INTO merge_ns_dml_merge.public.lance_merge_upsert AS t
USING (SELECT 999::BIGINT AS id, 'noop'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN NOT MATCHED THEN DO NOTHING;

CREATE OR REPLACE TABLE merge_ns_dml_merge.public.lance_merge_by_source_update AS
SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
UNION ALL
SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
UNION ALL
SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s;

MERGE INTO merge_ns_dml_merge.public.lance_merge_by_source_update AS t
USING (SELECT 1::BIGINT AS id, 'aa'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET s = src.s
WHEN NOT MATCHED BY SOURCE THEN UPDATE SET s = 'orphan';

SELECT id, s FROM merge_ns_dml_merge.public.lance_merge_by_source_update ORDER BY id;

CREATE OR REPLACE TABLE merge_ns_dml_merge.public.lance_merge_by_source_delete AS
SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
UNION ALL
SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s
UNION ALL
SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s;

MERGE INTO merge_ns_dml_merge.public.lance_merge_by_source_delete AS t
USING (SELECT 2::BIGINT AS id) AS src
ON t.id = src.id
WHEN MATCHED THEN DO NOTHING
WHEN NOT MATCHED BY SOURCE THEN DELETE;

SELECT id, s FROM merge_ns_dml_merge.public.lance_merge_by_source_delete ORDER BY id;

CREATE OR REPLACE TABLE merge_ns_dml_merge.public.lance_merge_branch_order AS
SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
UNION ALL
SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s;

MERGE INTO merge_ns_dml_merge.public.lance_merge_branch_order AS t
USING (
  SELECT 1::BIGINT AS id, 'x1'::VARCHAR AS s
  UNION ALL
  SELECT 2::BIGINT AS id, 'x2'::VARCHAR AS s
) AS src
ON t.id = src.id
WHEN MATCHED AND t.id = 1 THEN DO NOTHING
WHEN MATCHED THEN UPDATE SET s = src.s;

SELECT id, s FROM merge_ns_dml_merge.public.lance_merge_branch_order ORDER BY id;

CREATE OR REPLACE TABLE merge_ns_dml_merge.public.lance_merge_error_case AS
SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s;

MERGE INTO merge_ns_dml_merge.public.lance_merge_error_case AS t
USING (SELECT 1::BIGINT AS id, 'x'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN MATCHED THEN ERROR 'boom';

MERGE INTO merge_ns_dml_merge.public.lance_merge_error_case AS t
USING (
  SELECT 1::BIGINT AS id, 'u1'::VARCHAR AS s
  UNION ALL
  SELECT 1::BIGINT AS id, 'u2'::VARCHAR AS s
) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET s = src.s;

SELECT count(*) FROM merge_ns_dml_merge.public.lance_merge_error_case;

SELECT s IN ('u1', 'u2') FROM merge_ns_dml_merge.public.lance_merge_error_case WHERE id = 1;

CREATE OR REPLACE TABLE merge_ns_dml_merge.public.lance_merge_duplicate_delete AS
SELECT 1::BIGINT AS id, 'x'::VARCHAR AS s;

MERGE INTO merge_ns_dml_merge.public.lance_merge_duplicate_delete AS t
USING (
  SELECT 1::BIGINT AS id
  UNION ALL
  SELECT 1::BIGINT AS id
) AS src
ON t.id = src.id
WHEN MATCHED THEN DELETE;

SELECT count(*) FROM merge_ns_dml_merge.public.lance_merge_duplicate_delete;

DETACH merge_ns_dml_merge;
